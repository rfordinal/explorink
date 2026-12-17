# Power management

CPU frequency scaling on idle, and what it breaks if you switch activities
without going through a button press.

> **Optimisation review, 2026-08-06.**
> [`optimization/07-power-and-lifecycle.md`](optimization/07-power-and-lifecycle.md)
> adds the other half of this: `preventAutoSleep()` is one bool answering two
> questions, so the map screen pins the CPU at 160 MHz for as long as it is up
> and can never auto-sleep. Nothing has measured the device's current draw in any
> state, and that measurement is step 1 of that plan. Record the numbers here
> when they exist.

> **The measurement campaign lives in [`power-plan.md`](power-plan.md)**
> (2026-08-11): the TODO list, the run methodology, the ideas backlog and the
> table of runs. This file stays what it is -- findings about how power
> behaves. The plan says what to do about them.

## The scoreboard: every mode we have a number for, and what each feature costs

**One table, kept current. Everything else in this file is the story behind a
row of it.** Added 2026-08-21 because the numbers were scattered across three
documents and a run table, so nobody could answer "what does the radio cost"
without reading all of them.

> **Read this before quoting any mA number here (added 2026-08-21).** The
> afternoon of the day these rows were written, the same firmware in the same
> state read **25.6 mV/h at 4093 mV and 3.1 mV/h at 4046 mV**, and four legs in
> the plateau came out ordered impossibly -- connected below advertising. So
> inside the plateau **the discharge curve sets the slope, not the load**, and the
> mA column's single calibration pair is not global. `power-plan.md`, "The plateau
> problem", has the arithmetic and the two ways out. Rows below are marked for
> what they actually support. Nothing here is safe to put on the public site.

**The instrument is the voltage slope, in mV/h, on every X4 row. That is the
measured column there.** On a board with a fuel gauge it is not: the T5 S3 Pro
row's mA is read off a BQ27220 coulomb count and its mV/h is the derived one.
The 2026-09-03 ride showed the two instruments disagreeing by 3.4x about which
stretches of a ride were expensive, so which column is the measurement matters
(see "The T5 S3 Pro's first ride").
The mA column is derived, by scaling run 2's static window -- 32.9 mV/h against
24.0 mA, where the mA came from `dPct/100 * 650 mAh` on the spec-sheet capacity
(`power-plan.md`, run 2) -- and assuming the relation is proportional.
**[assumed]** A slope is also a function of state of charge, up to 5x across the
pack's range (`power-plan.md`, "Voltage slope is not a property of the state"),
so two rows measured at different voltages are not exactly comparable however
tight their error bars look.

**`batt_pct` is not a second opinion.** X4 carries no fuel gauge
(`BoardConfig.h`, `NO_GAUGE`), so `getBatteryPercentage()` falls to the
voltage-derived path and then smooths it with a 9/10-weighted EMA
(`lib/hal/HalPowerManager.cpp:150-176`) **[repo]**. It is the same ADC reading,
transformed and lagged -- agreement between percent-derived and slope-derived mA
confirms the curve, not the measurement.

### What each mode draws

Every row carries the conditions it was taken under, because none of them are
incidental: the **device**, the **build** (the map pinned 160 MHz before
2026-08-17 and throttles to 80 MHz after it), and the **voltage band** (which
decides how much of a slope is the discharge curve rather than the load).

> **Every measurement names its device. Standing instruction, 2026-08-21.** X4 is
> the hardware on the desk today; X4 Pro and X3 are targets, and a number from one
> is not a number from another. It is not a formality on this line: **one C3 binary
> drives X4 and X3** with the profile chosen at runtime, so the build string does
> not say which device wrote a row, while `LOW_POWER_FREQ` (10 MHz on X4, 80 where
> there is PSRAM), the panel controller, whether a fuel gauge exists and the cell
> itself all differ. A `board` column exists on branch `power-lab` (unmerged), so
> until that lands **no row carries a device** and the tables here say it instead
> (`PowerLog.cpp`, `BoardConfig::ACTIVE.name`); rows older than that read
> `UNRECORDED` and `tools/powercsv.py` says so out loud. **Every row in the tables
> below is X4 except the T5 S3 Pro row**, and that is stated rather than assumed.
> That row is also the one taken with a different instrument: the T5 S3 Pro has a
> BQ27220, so its mA is a coulomb count rather than a slope conversion, and it is
> not comparable to the rows above it by the error bars alone.

| Mode | Device | Radio | CPU | mV/h | ~mA | Date | Build | Band, duration | Confidence |
|---|---|---|---|---|---|---|---|---|---|
| Map, connected, fix/10 s, no modem sleep | X4 | connected | 160 | 58.9 | ~43 | 2026-08-15 | unrecorded (predates the `build` column) | 4220-3547 mV, 11.4 h | **[measured]**, mixed workload, whole discharge (see run 1) |
| Map, connected, fix/10 s | X4 | connected | 160 | 32.9 | **24.0** | 2026-08-16 | `9686ce21` | ~4178-3866 mV, 9.5 h static window | **[measured]**, the campaign's reference |
| Map, connected, fix/10 s | X4 | connected | **80** | 25.6 +/- 1.4 | ~18.7 | 2026-08-21 | `55c9ed26` | 4093-4068 mV, 61 min | **provisional** -- 25 mV of movement is real, but the mA conversion is not (see below) |
| Map, advertising, no phone | X4 | advertising | **80** | 10.6 +/- 1.1 | ~7.7 | 2026-08-21 | `55c9ed26` | 4068-4064 mV, 32 min | **not trustworthy** -- 4 mV of movement, four ADC counts; a repeat at 4046 mV read 5.3 |
| Home, nothing running | X4 | down | 10 | -- | -- | -- | -- | run 3's phase 1 sat inside the relaxation window | **[open]** -- the cheapest missing number |
| **Map in observation mode, radio off** | X4 | **down** | **10** | **12.27 +/- 0.18** | see note | 2026-08-22 | `0b99e70e` | 4151-4047 mV, **6 h 15 min** | **[measured]**, and the only row here taken across a wide enough band to trust: 104 mV of movement, 1.5 % error. **1.76 %/h, 56.8 h on a charge.** |
| **Map, connected, frontlight 40 %, GNSS on** | **T5 S3 Pro** | connected | **80** | -66.2 | **135** | 2026-09-03 | `0.2.0-t5s3pro` | 4048-3832 mV, **3.21 h** | **[measured]**, and the only row here whose mA is *not* a voltage conversion -- a BQ27220 coulomb count. **27 steps in 3.005 h = 134.8 +/- 1.5 mA, 11.1 h on a charge.** Was printed as 131 until 2026-09-04; that came from first-row-to-last-row, which counts a boot-entry step it did not measure. See "The T5 S3 Pro's first ride" |
| **Map, connected, frontlight OFF, GNSS on** | **T5 S3 Pro** | connected | **80** | -40.7 | **91** | 2026-09-04 | `0.2.0-t5s3pro` | 4013-3810 mV, **5.26 h** | **[measured]**, same gauge, same build, same screen. **31 steps in 5.092 h = 91.3 +/- 0.6 mA, 16.4 h on a charge.** The longest and tightest ride row in this file. See "The frontlight is tens of milliamps, not 8" |
| **Map, observation mode (BLE off, GNSS+LoRa rail still up)** | **T5 S3 Pro** | **BLE off, GNSS+LoRa up** | -- | -- | **~93.5 VBUS (whole-run) / ~90.9 VBUS (steady) -- NOT endurance, see note** | 2026-09-19 | unrecorded (`ENABLE_BATT_CMD` not compiled in, build string unread this run) | 7.5 h continuous, VBUS meter; battery 100%->89% over the same window | **[measured]**, but the VBUS mA is not board draw and USB stayed connected the whole run, so it is not an endurance number -- battery actually lost 11 % (21.98 mA, itself still a plugged-in figure). See "Observation mode on T5 S3 Pro is not a radio-down floor" below for the arithmetic and what is still `[open]` |
| Tile sync, transfer running | X4 | connected | 160 | -- | -- | -- | -- | never run | **[open]** (campaign state 4) |
| Light sleep, radio up | X4 | advertising | -- | -- | -- | -- | -- | needs the `CONFIG_PM_ENABLE` build | **[open]** (experiment 3) |
| Deep sleep, latch held | X4 | off | -- | -- | -- | -- | -- | needs a meter | **[open]** (experiment 1) |

### Observation mode on T5 S3 Pro is not a radio-down floor

**Measured 2026-09-19, USB inline meter (JT-UM120/FNB58), T5 S3 Pro board A,
overnight, 00:48-08:20.** 18 chunks of exactly 1500 s each, no meter deaths, no
manual intervention. Full log: `tools/usbmeter_read.py`, one chunk per
invocation (the meter's own USB-port reset on each start is what makes chunking
survive its documented death mode -- `docs/usb-power-meter.md`, "One reader per
run").

Raw VBUS current fell into two phases:

- **Chunks 1-2 (50 min): a settling tail.** Three burst events, ~80 s each,
  peaking 350-480 mA, at roughly 0s/272s/638s into the run, then nothing.
- **Chunks 3-18 (6 h 40 min): dead flat.** 90.35-91.0 mA on every single chunk,
  zero events above 0.2 A.

Aggregate over all 18 chunks: 701.283 mAh, 3664.284 mWh, 27000.1 s (7.500 h) ->
**93.5 mA whole-run average**. Chunks 3-18 alone (16 chunks, 6.667 h): 605.745
mAh -> **90.86 mA steady-state average**.

**Why it is this high.** X4's observation-mode row above is 12.27 mV/h, about
11-13 mA equivalent, because observation mode on X4 means the radio is down and
the CPU floors at 10 MHz -- there is nothing else on that board to keep running.
T5 S3 Pro has GNSS and LoRa, and neither is gated by observation mode:

- `MapActivity.cpp:2809-2822` -- the GNSS receiver (and LoRa, which shares the
  same power rail through `gnssPowerEnable()` in `main.cpp`) starts when the map
  screen opens and is deliberately **not** tied to which screen mode is active:
  "The receiver comes up with the map and goes down with it, when the rider
  asked for it... not something to leave on behind a screen that is not using a
  position." It only stops in `onExit()` (`MapActivity.cpp:3160`, `gnss.end()`),
  i.e. when the map activity itself is left.
- `docs/map-observation-mode.md` and `ble-advertising.md` ("Observe mode: no
  radio when there is nothing to send or receive") describe exactly one radio
  being gated by observation mode: BLE advertising. GNSS and LoRa are not
  mentioned because they are not touched.

So this run measured "map open, BLE off, GNSS+LoRa rail fully powered" -- a
real and useful number, just not the radio-down floor the row name implies on
X4. The settling tail in chunks 1-2 is consistent with a GNSS acquisition
finishing and the receiver moving from search to steady tracking, though that
mechanism is **[assumed]**, not traced in code this session.

**The first version of this section computed endurance straight off the VBUS
average (93.5 mA -> "13.6 h") and it was wrong, caught by the maintainer the
same morning: the phone's own battery read 100 % at the start of the run and
89 % at the end.** 11 % of the 1500 mAh nameplate is 165 mAh over the run's
7.508 h wall clock (00:48:45-08:20:14) -- **21.98 mA actually left the
battery**, a quarter of what the meter read at VBUS. The reason is method,
not arithmetic: **the meter can only read anything with USB connected**, and
with USB connected the system runs substantially off VBUS directly, not off
the battery. VBUS current and battery discharge current are two different
things whenever a charger sits between them, which is exactly what
`docs/usb-power-meter.md` already says ("VBUS milliamps are not board
milliamps") and what this whole campaign's method (c) already leans on
(difference two VBUS states, never read one VBUS number as absolute
consumption). Computing an absolute endurance figure directly from one VBUS
average broke that rule.

**What the two numbers together do support:** since the battery net
*discharged* the whole night despite being plugged in, charging was not doing
anything material -- if it had been, the battery would have gained charge, not
lost 11 %. So essentially all of the ~476-489 mW pulled from the wall went
either straight to powering the system or was lost in the charger's own
conversion, and only the shortfall the wall could not cover (the 21.98 mA)
had to come from the cell. That overhead -- the "cable's own consumption",
arithmetically -- is a power-domain subtraction:

```
P_vbus = V_bus_avg * I_vbus_avg  = 5.23 V * 93.5 mA  ~= 489.0 mW  (measured)
P_batt = V_batt_avg * I_batt_avg = 4.10 V * 21.98 mA ~=  90.1 mW  (V_batt [assumed],
                                                            no gauge this run;
                                                            high-SoC band, 100->89%)
base_sum (charger/cable overhead, invisible to the battery ledger)
        = P_vbus - P_batt ~= 398.9 mW  (~82 % of what the meter read)
```

`base_sum` is not waste in the everyday sense -- most of it is the system's
real, useful power draw, just delivered by the cable instead of the cell. It
answers "how much of the meter's number never touched the battery", not "how
much power this state truly costs."

**What none of this answers, and stays `[open]`:** the actual unplugged,
battery-only draw in this state. **21.98 mA is not that number either** -- it
is "how fast the battery drains while a charger is also feeding the system",
which is a different, easier state than running on the cell alone (no free
489 mW subsidy from the wall). Pull the cable entirely and the whole system
load falls on the battery; the honest way to that number is the same one the
two T5 S3 Pro rows above already use -- an unplugged run against the BQ27220
gauge (`CMD:BATT`), not this meter. That command was unavailable on this run's
build (see below), so this remains the next thing to measure, not something
derivable from tonight's data.

**What this run could not check, and why:**

- **No BQ27220 gauge cross-check.** `CMD:BATT` answered `ERR unknown_command`
  on the build running that night -- `ENABLE_BATT_CMD` was not compiled in, so
  there was no coulomb-count second opinion the way the two rows above have.
- **Charging-terminated status was not queried** (`CMD:CHARGE` timed out rather
  than answering during setup, and it was not retried with a DTR/RTS pulse
  because that risks resetting the S3 mid-run -- `CLAUDE.md`, "Never reset the
  device to observe it"). **Resolved indirectly by the battery reading**,
  though: a cell that was materially charging would have gained percentage
  overnight, not lost 11 %, so charging was not doing anything significant
  during this run even though the command never confirmed it. **The net-loss
  argument alone cannot rule out a small charge current running at the same
  time as a larger system draw** -- the cell nets negative either way, and
  `base_sum` cannot be split into "charger overhead", "system power fed
  straight from VBUS" and "a trickle still going into the cell" from this
  data alone. **The clean way to settle it: run the same state with the USB
  cable unplugged entirely** -- no VBUS, no charger in the loop, battery
  percentage or the BQ27220 gauge as the only instrument. That also is the
  only way to get the true unplugged endurance number (see above), so it
  closes both open questions in one run.
- **Build identity unread.** The running build's version string was not
  captured (same reason as above -- no serial command was retried after the
  first two timed out, to avoid disturbing the state being measured).

Raw per-chunk logs (18 files, ~4-7 MB each) are not committed; they live in the
session's scratchpad from the run that produced this section, available to
reprocess if the exact per-sample trace is ever needed.

### What each feature costs

Every row is a difference of two rows above, so it inherits both their caveats.

All rows are **X4**. A feature's cost is not portable across the line: X3 has a
fuel gauge and a different panel controller, and a PSRAM board's low-power floor
is 80 MHz rather than 10, so the same change buys different amounts.

| Change | delta mV/h | delta mA | From | Same build? | Confidence |
|---|---|---|---|---|---|
| Turn on BLE modem sleep | **-26.0** | ~-19 | 2026-08-15 `unrecorded` 58.9 -> 2026-08-16 `9686ce21` 32.9 | no | **[measured]**, and a *lower* bound on the saving: run 2 did ~2x the panel work and ~4x the loop work |
| Throttle the map 160 -> 80 MHz | **-7.3** | ~-5.3 | 2026-08-16 `9686ce21` 32.9 -> 2026-08-21 `55c9ed26` 25.6 | no | suggestive only: two builds five days apart, different panel activity, different charge state |
| The phone link, its 10 s fixes and the marker redraws they cause | **+15.0** | ~+11 | 2026-08-21 `55c9ed26`, leg 3 10.6 -> leg 2 25.6 | **yes, one boot** | **upper bound**: the legs differ in charge state and the A-B-A leg that would have cancelled it was lost |
| Bringing the radio up at all | -- | -- | wants advertising minus a clean radio-down leg | -- | **[open]** |
| Parking our own loop | -- | -- | only pays under `CONFIG_PM_ENABLE` | -- | **[open]** (`power-idle-sleep.md`, "S2's missing half") |

The "same build?" column is the one to read first. Only the third row compares
two states of **one binary on one boot**, which is the whole reason the power lab
screen exists (`power-idle-sleep.md`, "The power lab screen"): the other two rows
difference two firmwares and call the remainder a feature.

> **The mA column is the weak one, and run 5 shows why.** Its 12.27 mV/h converts
> to 9.0 mA through run 2's calibration pair and to 11.4 mA through the pack
> percentage -- two routes off the same ADC reading, 25 % apart. Percent per hour
> needs no capacity assumption and no conversion at all, so **prefer %/h for
> anything quoted** (`power-plan.md`, "Endurance without the 650 mAh assumption").

**Against the target.** The campaign wants 9.0 mA parked (`power-plan.md`, "The
target"). The advertising leg read ~7.7 mA, which would mean route A had met the
parked target on shipped hardware -- **and that claim did not survive the same
afternoon.** A repeat of the same state 90 minutes later read half of it, and a
connected leg read less than either, which cannot be true. What the day actually
establishes is narrower: the map runs at 80 MHz, `full_clock_ms` says it stays
there, and the riding case at 4093-4068 mV moved 25 mV in an hour. Whether the
parked state is 4 mA or 8 mA is **[open]**, and this instrument cannot close it
inside the plateau.

### The measurements we do not have, cheapest first

**The other half of the scoreboard.** Every `[open]` row above, plus every
feature whose cost nobody has differenced, with the method attached so any
session can pick one up. Ordered by information per hour of device time.

Two things decide the cost of a row: whether it needs a **flash** (build, lock,
ask, and a rebased-branch check) and whether it needs a **meter** (nobody has
one yet). Everything in the first group needs neither -- one boot, the map or
Home screen, and `tools/blefakephone.py`.

**No flash, no meter.** All of these run on whatever firmware is on the device,
in the 4.05-3.80 V band, 20-minute legs, A-B-A with the interesting state in the
middle:

| # | Measurement | Answers | Method | Cost |
|---|---|---|---|---|
| M1 | Home, radio down, 10 MHz | the idle floor, and the only state where 10 MHz is legal | Home screen, untouched, one leg | 20 min |
| M2 | Send cadence 7 s vs 30 s, pinned position | **the radio alone**, nothing else -- see "Who decides whether a fix is worth a redraw" below | `blefakephone --pos ... --interval 7` / `30`, A-B-A. Verify rather than assume the isolation: `ref_window` and `panel_busy_ms` deltas must match across legs | 60 min |
| M3 | Send cadence 7 s vs 30 s, moving | the same knob as a rider feels it, redraws included -- only worth running **after** M2, and only if M2 says the radio is not the cost | `--track ... --track-kmh 50`, A-B-A | 60 min |
| M4 | Fast vs slow advertising | whether `maybeEnterSlowAdvertising()` (`BlePositionServer.h:501`) is worth anything | advertising leg long enough for the slow interval to engage, against one where a central keeps re-appearing | 60 min |
| M5 | Freshness check and autosync on vs off | two rider-facing toggles nobody has priced, and both spend radio | `CMD:SETTING` flips them without walking the menu (`src/main.cpp`, the `SETTING` allow-list) -- devel build, it is gated on `ENABLE_SETTING_CMD` | 60 min |
| M6 | The marker redraw itself | separates panel from radio: same fix cadence, position moving vs pinned | `--pos` against `--track` at one cadence | 40 min |
| M7 | Tile sync, transfer running (state 4) | the worst case, and the only state with the panel and the radio both busy | a real transfer driven from the laptop | 20 min + a build to push |
| M8 | WiFi mode (web server up) | never measured at all, and it decides whether Wi-Fi Fast Sync is cheap or expensive | Home -> WiFi, one leg, no client attached | 20 min |
| M9 | `PowerLog` itself | whether the instrument is a term in the budget: one SD write a minute | hard without a second instrument -- **do it last**, or by comparing a build with logging off | 40 min |
| M16 | **Observation mode with the radio off** | the map at a **10 MHz** floor -- see below | one leg in observation mode, untouched, once the feature lands | 30 min |

**Needs a flash** (build from the frozen base, lock, ask, archive the binary):

| # | Measurement | Answers | Precondition |
|---|---|---|---|
| M10 | Experiment 3, `CONFIG_PM_ENABLE` light sleep | go/no-go for S2, plus the residency number that decides how much of the parked-loop work gets built | `env:powerlab` build with the four PM options (`power-test-runbook.md`) |
| M11 | Connection interval 15 ms vs 50 ms | what the throughput fix costs when nothing is transferring (the device now asks for 12 units, and since 2026-09-03 asks for exactly 12 with no window) | one option per build |
| M12 | Experiment 6, `CONFIG_BT_CTRL_LPCLK_SEL_RTC_SLOW` | the only remaining path to a sub-milliamp parked floor | needs M10's rig; slope near ADC noise, so overnight or a meter |
| M13 | 10 MHz vs 80 MHz idle floor, radio down | how much the BLE-safe floor costs when the radio is not even up. **X4 only** -- a PSRAM board has no clock below 80 to compare (see "A PSRAM board's floor is 80 MHz too") | two builds, or a lab-screen state that forces each |

**Needs a meter** (none owned; `power-test-runbook.md`, "The instrument
problem"):

| # | Measurement | Answers |
|---|---|---|
| M14 | Experiment 1, the board's own floor | bounds every sleep state and most of what a crystal board would buy |
| M15 | Per-state absolute draw | replaces every derived mA in this file with a measured one, in minutes instead of hours |

**What would change the ordering.** M1 and M2 are the two cheapest rows that
close a column of the scoreboard, so they go first. M10 is the most valuable
single run in the whole campaign and the only one on this page that can *fail* in
an interesting way -- a driver breaking under DFS plus light sleep is the finding
that ends route B.

### T5S3: GNSS + BLE priority, what the design question needs

Added 2026-08-31. T5S3 is the first device on this line with an onboard GNSS
receiver (`lib/Gnss/`, `docs/gnss.md`) -- so unlike X4/X3, it can source
position from its own receiver, from the phone over BLE, or both, and the
firmware has to pick a duty cycle between them. Everything above this line is
X4; **every row below is T5S3**, a different battery pack and a different
radio pair (GNSS + LoRa share a rail, `docs/gnss.md`, "The power rail is shared
with the LoRa radio"), so none of the X4 numbers transfer.

**Framing, corrected 2026-08-31 (maintainer):** a design that keeps G2's
low-duty background fix running whenever the phone is not connected is not
"the device depends on the phone when connected." Losing BLE only drops the
update rate back to the G2 baseline (never to zero); the phone is a bonus
layered on an always-present floor, not a precondition (Téza `V47`: "Optimum
je nezávislosť od telefónu. Každá závislosť na ňom je stav, ktorý sa
odstraňuje, nie vlastnosť, ktorou sa produkt vysvetľuje.").

**No flash, no meter** (whatever firmware is on the board, `CMD:GNSS` and
`tools/blefakephone.py` drive both ends):

| # | Measurement | Answers | Method |
|---|---|---|---|
| G1 | GNSS cold start, current x duration | the worst case a duty-cycled design pays on every wake, if G5 says warm start is not available | `CMD:GNSS SEND BACE040006020000010204000704` (`CFG-RST`, `StartMode` 2), meter in series (T-579). **Measured 2026-09-11**: that one frame empties ephemeris and almanac both. A rail drop of 300 s does the same and costs 5 minutes |
| G2 | GNSS warm/hot start, current x duration, ephemeris fresh | what a low-duty background fix actually costs -- the number the whole scenario turns on | same rig, receiver left powered between legs |
| G3 | GNSS continuous tracking, steady state | the standalone-only floor (no phone) | `CMD:GNSS ON`, left running, no BLE |
| G4 | BLE idle/advertising baseline on S3 | S3's own number -- the C3 rows above do not apply | advertising, no phone, meter in series |
| G5 | BLE position packet cost | the "phone as bonus" path's real price, not assumed cheap | `blefakephone.py --pos`, one cadence |
| G6 | BLE tile-fetch burst | the bursty cost, separate from position | one missing-tile fetch driven from the laptop |
| G7 | Baseline, GNSS off + BLE off | what every mode above is measured against | Home screen, T5S3, meter in series |

**Needs an answer before a design, not a meter** (blocks the scenario, not just
a number):

- **Does the GNSS chip keep ephemeris across a full power-off (a VBAT/backup
  domain), or does every rail cycle force a cold start?** **Answered on
  hardware, 2026-09-11 (T-209): it keeps it, for a few minutes.** The L76K on
  the T5 S3 Pro came back holding the same ephemeris and the same almanac after
  a rail drop of 60 s and of 180 s, and came back empty after 300 s. So a
  duty-cycled design that wakes more often than about every 3 minutes pays G2
  and not G1, and one that sleeps longer pays G1. The instrument is
  `NAV-STATUS`, not `CMD:GNSS EPH` -- `docs/gnss.md`, "Ephemeris survives a
  rail drop of 180 s and not 300 s". T-579 is still the idle-current task this
  reuses.
- **Where between 180 s and 300 s the window closes.** Two measurements bracket
  it and nothing narrows it; each extra point costs one rail drop and one
  `NAV-STATUS` read. It matters because it is the scheduler's maximum sleep.
- **Whether `StartMode` 1 gives a warm start that keeps the almanac.**
  `StartMode` 2 is measured and empties everything; 1 is untried. A start that
  drops the ephemeris and keeps the almanac would be the gear this table's G2
  row is about, and it costs one frame to find out.
- **Ephemeris validity window** -- how long before a warm start degrades
  toward a cold one. Sets the maximum interval a "fix every N minutes"
  scheduler can use before it stops being warm.
- **T5S3 battery capacity (mAh)**, spec-sheet or measured -- without it none of
  G1-G7 convert to a runtime number, same caveat as the X4 650 mAh figure
  above.

**How this maps to the scenario, once G1-G7 exist**: phone-connected mode
(BLE primary, GNSS low-duty per G2) costs roughly `G4 + G5 + (fixes/hour x
G2)`; phone-disconnected mode (GNSS primary) costs roughly `G3`; the interval
between G2 fixes is bounded above by the ephemeris validity window and below
by how much position staleness the current use tolerates (moto vs hiking --
the two personas differ by an order of magnitude in how stale a dot can be
before it reads as wrong). None of this is measured yet -- table above is
what closes it, cheapest first.

**Cross-reference, added 2026-08-31 during retrospective**: `docs/device-choice.md`,
"Would onboard GNSS let us switch BLE off" already tracks the same question one
level up (X4 Pro architecture, not T5S3-specific), under **T-522**. Two things
from there apply here unchanged:

- **The redraw-entanglement trap.** Run 3's BLE-connected leg on X4 measured the
  link *and* ~47-50 marker redraws an hour together, and the two have never been
  separated -- so its 2.4x figure is not "what BLE costs," it is "what BLE plus
  the redraws it causes costs." G5 and G6 above need the same separation: a leg
  with fixes arriving and redraws suppressed, against a matched-voltage
  advertising leg, or T5S3 repeats the same unusable number.
- **A vendor number exists for the receiver class, and it was already misused
  once.** u-blox specifies the M10 platform (same as the LilyGo board's
  MIA-M10Q) at "less than 25 mW" continuous tracking -- roughly 7.6 mA at 3.3 V,
  before regulator loss (`u-blox.com/en/product/max-m10s-module`, `[cited,
  vendor]`). Use it only as a rough cross-check on G2/G3 once measured, never as
  a substitute for measuring: an earlier version of `device-choice.md` set this
  same figure against a retracted mA number and concluded GNSS "roughly doubles"
  the parked draw, and that conclusion was withdrawn the next day.

T-579 above is cited from `firmware/explorink` branch `feat/t5s3-gnss`
(`docs/gnss.md`), not yet merged to `develop` -- grepping this parent repo's
`docs/TODO.md` for it finds nothing until that branch lands.

### Observation mode: why M16 is the run to spend a night on

**The mechanism is the previous section** ("Observe with BLE off drops the floor
to 10 MHz for free", written by the session that built it, with the
`nimble_port_deinit()` chain read off the pinned IDF). Merged to `develop` as
`b8b11535` on `ble-follow-only`, and flashed to the device 2026-08-21 in a
combined build with the Observe marker fix. **Its own commit says untested on
hardware**, so the first long run in this state is also that feature's hardware
test.

What this section adds is why it is worth a whole night rather than a slot in a
list.

**It is the 48 hours of the hike budget.** The scenario the 72-hour target is
measured against splits into ~24 walking hours and ~48 stopped ones
(`power-plan.md`, "The scenario the 72 hours has to hold for"), and the stopped
half is exactly this: map up, nothing arriving, nobody panning. If Observe-idle
lands near 2-3 mA, the stopped half costs ~130 mAh of a 552 mAh budget and three
days stops being blocked on light sleep working with the link up. If it lands
near 8 mA, it does not.

**And it is the one state a single long run can actually price**, which matters
after run 4. Short comparative legs fail inside the voltage plateau, but a single
state held for 8 hours moves the pack far enough to be read: at 3 mA that is
~24 mAh, tens of ADC counts, well clear of the counting noise that made run 4's
legs unreadable (`power-plan.md`, "The plateau problem"). So the instrument this
campaign already owns can answer this one -- no alternation, no meter.

**It is also the parked-loop policy's natural first consumer.** Observe has no
link to keep responsive, so its parked cadence is bounded by one thing: the ADC
button ladder is polled, never interrupt-driven, so **the parked cadence is the
worst-case delay between a press and it being seen** (`power-idle-sleep.md`, "The
parked policy"). 50 ms today; 200-300 ms would still feel instant and cut the
wake count 4-6x; a second would feel broken. That bound is why
`src/ParkedLoopPolicy.h` takes the cadence as data rather than picking a number.

**Prediction, stated to be refuted:** the cheapest map state on shipped hardware,
below every figure in the table above, because it drops the radio and 8/10 of the
clock at once. **What would refute it:** the 10 MHz APB penalty landing somewhere
unexpected -- the SD write each minute, the ADC poll -- and eating the saving. And
one functional risk worth watching in the same run: `end()`/`begin()` across the
Follow/Observe boundary is a NimBLE deinit and re-init, which is the operation
that hung the device at a low clock back in 2026-08-04.

### Who decides whether a fix is worth a redraw -- and why M2 is a design question

The question behind M2 is not a number, it is **which side thinks**: can the
phone be generous on the wire and leave the panel to decide whether a fix
deserves ink, or does the Android app have to reason about what it sends?

**The device already decides, and run 3 proves it.** In the connected leg
positions arrived every 10 s -- six a minute for an hour -- and the marker was
never redrawn once. Two thresholds do that, both device-side:

- `MapFollow::kMinMovePx` = 8 px: a fix that moves the marker less than that
  changes nothing (`src/activities/map/MapFollow.h:92`) **[repo]**.
- `kKeepInMarginPx` = 80 px: the viewport is only reset when the marker leaves
  its margin (`MapFollow.h:34`) **[repo]**.

**And the panel work that did happen was not caused by fixes at all.** Run 3's
connected leg shows ~2 windowed refreshes a minute, which is
`kHeaderBarsRepaintMs` = 30 s -- and that constant is a *floor between two
repaints caused by nothing but a moving bar count*, i.e. RSSI sitting on a
threshold and flipping (`MapActivity.cpp:157,1282`) **[repo]**. It is why the
advertising legs show zero refreshes: no link, no RSSI, no bar churn
**[measured]**.

So the panel half of the question is answered: **generosity on the wire does not
buy redraws.** What is unmeasured is the wire itself, and that is exactly M2.

Two outcomes, and they point at different work:

- **The radio is cheap.** Then the phone can stop thinking: `SendPolicy`'s
  cadence gating (`MIN_INTERVAL_MS`, `WALKING_MIN_INTERVAL_MS`,
  `MOVE_THRESHOLD_M`) is spending complexity to save nothing, and dropping it
  would also remove logic a second client has to reproduce -- the phone-side
  portability rule in the parent `CLAUDE.md` counts that as a real saving.
- **The radio is not cheap.** Then the gating earns its keep, and the next
  question is whether the *thresholds* are right rather than whether they should
  exist. `docs/send-interval-analysis.md` (parent repo) is where that reasoning
  already lives.

## The device measures itself now

**Added 2026-08-11.** Two instruments, one vocabulary:

- **`/explorink/power.csv` on the SD card**, one row per minute
  (`src/PowerLog.cpp`, `PowerLog::kIntervalMs`). Written on every screen, from
  boot, with no phone and no cable needed. This is the only instrument that
  works for the baseline that matters most -- the device on battery with
  nothing connected.

  Two format rules, both added 2026-08-16 after reading a real file:
  - **Every row carries `build`** (`TRAILINK_VERSION`) as its last column. The
    device appends across boots, so one file holds rows from several firmwares
    and nothing else in the row says which. Run 1's file has 61 boots in it and
    no way to tell their builds apart -- that is the gap this closes.
  - **The header is written once per boot**, not once per file. It is therefore
    also the boot marker, and a file stays readable across a column change
    because each boot's rows carry their own column list. **A reader must skip
    any line starting with `uptime_s`.**
- **`stats` on the map console** (`src/activities/map/MapCommandParser.h`, the
  grammar block; `MapConsoleState::writeStats()`), answered over BLE or USB.
  Same key names as the CSV columns, deliberately, so one script parses both.
  Wired by `MapActivity` and `TileSyncActivity` through
  `fillMapPowerStats()` (`src/activities/map/MapPowerStatsProvider.h`).

Both read `PowerTelemetry` (`lib/PowerTelemetry/PowerTelemetry.h`), which
counts what costs power at the places that spend it:

| Counted | Where it is counted |
|---|---|
| Panel refreshes by waveform, plus a windowed-update bucket | `lib/hal/HalDisplay.cpp`, `displayBuffer()` / `displayBufferAsync()` / `refreshDisplay()` / `displayWindow()` |
| Panel busy time (ms blocked in a refresh) | same, plus `waitRefreshComplete()` |
| Milliseconds at full clock vs. throttled | `lib/hal/HalPowerManager.cpp`, `setPowerSaving()` |
| Main-loop iterations, busy ms, worst iteration | `src/main.cpp`, end of `loop()` |

Counters are cumulative since boot. Differencing two rows is the analysis;
the device never writes a delta, because a delta lost with a failed row is
lost for good.

**Battery is reported in millivolts, not just percent**
(`HalPowerManager::getBatteryMillivolts()`, 8 averaged ADC reads). On X4 the
percentage is a third-order polynomial over exactly that number
(`BatteryMonitor::percentageFromMillivolts()`,
`freeink-sdk/libs/hardware/BatteryMonitor/src/BatteryMonitor.cpp:443-456`), and
one percent of a 650 mAh cell is 6.5 mAh -- around twenty minutes of riding at
the draws measured below. Two firmware builds cannot be told apart by it.

**Verified on hardware 2026-08-11** (build `f6372ea6`, X4): `stats` answers
over both channels -- USB serial and BLE -- with 16 lines each and plausible
values. `power.csv` writes without an error line on serial across a 2.5-minute
boot, but **nothing has read the file off the card yet**; that is the one part
of the instrument still unproven.

What the first two `stats` calls already settled, both previously read-only
claims:

- **The map screen never throttles.** Across 41 s on the map, `full_clock_ms`
  rose 29,769 -> 70,470 while `throttled_ms` stayed frozen at 74,452 -- every
  millisecond of it at full clock. The Home screen before it had done the
  opposite (`[PWR] Going to low-power mode` 3 s after boot). Confirms
  `power-management.md` item 3 and `optimization/07`'s reading of
  `preventAutoSleep()`.
- **The loop really does run at ~100 Hz on the map.** 4,008 iterations in
  41 s, against ~33/s on the Home screen. Confirms item 4's premise.

**`rssi()` returns 0 on a live link.** The `INFO rssi_dbm=` line was absent
from a `stats` answered over BLE, i.e. with a central definitely connected and
the handle set (`BlePositionServer.cpp:601-605` returns 0 when
`ble_gap_conn_rssi()` fails). So either that HCI path is unavailable on this
build or the call errors for another reason. Pre-existing -- `rssi()` had no
caller before `stats` -- and not yet chased. Open.

The header status row consumed this value directly and, on a failure,
rendered it as full signal (0 passes every `bleBarsForRssi` threshold) --
fixed on the consumer side, 2026-08-13: `MapActivity::resolveBleBars()` now
holds the last bar count a non-zero reading produced instead of remapping a
0. See `docs/map-header-status.md`, "A failed rssi() read must not draw full
signal". This does not touch `ble_gap_conn_rssi()` itself -- if the HCI call
is failing every time on this build, the bars will sit at whatever they were
on the last connect and never move, which is still wrong, just a different
wrong. That underlying failure is still open, still here.

## Temperature in power.csv

**Added 2026-12-12, T-2147. Run indoors on a T5 S3 Pro (board A) and an X4
Pro the same day, and on an X3 on 2026-12-14; not yet run outdoors cold**,
which is what the columns are for.
Every cold-weather claim before this rested on a rider's word: the T5 S3 Pro
failed on a ride at about -5 C and no row on its card said so (parent
`docs/TODO.md`, BUG-040). `power.csv` now ends with two columns after
`lv_rung`:

| column | source | unit |
|---|---|---|
| `gauge_temp_c` | the fuel gauge's temperature register (`src/BoardTemps.cpp`, `gaugeDeciC()`) | C, one decimal |
| `die_temp_c` | the ESP32's on-chip sensor (`src/BoardTemps.cpp`, `dieDeciC()`) | C, one decimal |

**An empty field means no reading**: no source on this board, a failed read, or
a value outside -50.0..130.0 C (`src/TempReading.h`, `plausibleOrNone()`). It
is never written as `0.0`, because 0.0 C is a real winter reading. The window
exists for the two words a failed BQ27220 read produces, `0x0000` (-273.1 C)
and `0xFFFF` (+6280.4 C).

**Neither column is the air.** They sit in different places, so both are
logged and named rather than one picked.

### What `gauge_temp_c` reads, per board

| board | gauge | register | what it measures |
|---|---|---|---|
| T5 S3 Pro | BQ27220 | `Temperature()`, 0x06, 0.1 K | the gauge's internal sensor when Operation Config A `[TEMPS]` is clear, a thermistor when it is set (SLUUBD4A Table 2-5). Clear in both known tables, and board A reads its internal sensor (measured, below) |
| X3 | BQ27220 | same | same. Its gauge carries TI's default 3000 mAh (`src/main.cpp`, above `cellMah()`), and it reads its internal sensor (measured, below) |
| X4 Pro | CW2017 | `TEMP`, 0x06, one byte | a battery NTC on the gauge's `TS` pin, per the CW2017 datasheet. `[open]`, see below |
| X4 | none (ADC) | -- | empty |

**Both tables we know of select the gauge's own sensor; a bench read
confirms it per board.** SLUUBD4A's default for Operation Config A is
`0x0484` (data memory 0x9206), and LilyGo's factory table for the T5 S3 Pro
writes `0x0C8C` (parent `docs/t5s3-power-path.md`, "LilyGo's own repo for this
exact board does provision the gauge"). Both have bit 7 of the high byte,
`[TEMPS]`, clear (SLUUBD4A 4.1.2, Table 4-2), so `Temperature()` is the
gauge's internal sensor on the PCB, not the cell. What a given board's gauge
actually holds is still a read, not a derivation, so `CMD:BATT` now prints
`temp_c` (0x06) beside `int_temp_c` (0x28, `InternalTemperature()`, always the
internal sensor, SLUUBD4A 2.19). Equal on a board settles it there.
**Board A, 2026-12-12: `temp_c=27.8 int_temp_c=27.8`**, so `gauge_temp_c` on
that board is the gauge's die on the PCB. **X3, 2026-12-14: `temp_c=24.9
int_temp_c=24.9`**, same answer. Board B is unread. On the
T5 S3 Pro the battery connector's NTC pin goes to the BQ25896 charger's divider
(parent `docs/t5s3-power-path.md`, "The NTC divider"), not to the gauge --
read off the schematic, not tested.

**Reading a gauge directly:** `CMD:BATT` is compiled in where
`ENABLE_BATT_CMD` is set, `env:t5s3pro` and `env:default` (`platformio.ini`),
so a T5 S3 Pro, X3 or X4 answers it. `env:x4pro` leaves it out: read the X4
Pro off its card, File Transfer, Join a Network,
`curl 'http://<ip>/download?path=/explorink/power.csv'`.

The register is unsigned 0.1 K. Subtracting 2731 leaves a +0.05 C bias, half
the register's resolution (`src/TempReading.h`, `bq27220DeciKToDeciC()`).

**SLUUBD4A contradicts itself about `[WRTEMP]`.** Table 2-5 heads that column
"Operation Config B [WRTEMP]"; section 4.1.2 puts `WRTEMP` at bit 0 of
Operation Config A's high byte. Nothing here sets it, so it does not change
the reading, but read 4.1.2 before writing it.

**The CW2017 reading is `[open]` twice.** The register map came from Ghidra
on the X4 Pro's OEM firmware (`freeink-sdk`
`libs/hardware/BatteryMonitor/src/BatteryMonitor.cpp`, the CW2017 block), and
that map has no TEMP entry. Address 0x06 and the formula `-40 + raw / 2` C
come from CellWise's CW2017 datasheet (CW2017-DS V1.0) as found by a research
pass on 2026-12-12; nobody here has opened that PDF yet. What a CW2017 reads
with no NTC on `TS` is not documented there either, and nobody knows whether
the X4 Pro's cell carries one.

**The first X4 Pro rows, 2026-12-12, indoors, cable in, 100 %:** 29.0, 29.0,
29.5 C. That is a plausible temperature moving in the register's 0.5 C steps,
not a rail: raw 0 would read -40.0 and raw 255 would read 87.5. It does not
prove an NTC. Only a change of surroundings does: a value that follows a cold
room is an NTC, a value that stays put is not. Board A's gauge read 27.8 C on
the same desk at the same time.

### What `die_temp_c` reads

The ESP32's internal sensor, through the IDF driver (`esp_driver_tsens`,
pinned IDF 5.5.2). Same code on the C3 and the S3: both have
`SOC_TEMP_SENSOR_SUPPORTED` and the same range table.

- **Range and error**, from the pinned IDF
  (`components/soc/esp32s3/temperature_sensor_periph.c` and the `esp32c3`
  twin): +-1 C over -10..80 C, +-2 C over -30..50 C, +-3 C over -40..20 C. The
  sensor measures -40..125 C
  (`hal/esp32s3/include/hal/temperature_sensor_ll.h`,
  `TEMPERATURE_SENSOR_LL_MEASURE_MIN/MAX`).
- **The install range does not clip a cold reading.** It is installed for
  -10..80 C, the 1 C range, and the IDF re-selects the range on every read
  that falls outside it (`components/esp_hw_support/sar_periph_ctrl_common.c`,
  `temp_sensor_get_raw_value()`).
- **Enabled only for each read**, then disabled. Arduino's `temperatureRead()`
  (`cores/esp32/esp32-hal-misc.c`) enables it once and never disables it,
  which holds the SAR power claim for the whole boot
  (`sar_periph_ctrl_common.c`, `temperature_sensor_power_acquire()`). On the
  C3 that claim is shared with the ADC through a reference count
  (`adc_apb_periph_claim()`), so the X4's battery ADC is not disturbed.
- **It runs warm, and it follows the load within a minute.** The sensor sits
  in the chip doing the work. Measured 2026-12-12, indoors, against the
  gauge column in the same row:

  | board | row | `cpu_mhz` | gauge | die | die minus gauge |
  |---|---|---|---|---|---|
  | T5 S3 Pro A | Home, idle | 80 | 27.8 | 28.2 | +0.4 |
  | T5 S3 Pro A | Home, buttons pressed | 240 | 27.8 | 29.2 | +1.4 |
  | X4 Pro | Home, idle | 80 | 29.0 | 29.1 | +0.1 |
  | X4 Pro | File Transfer, Wi-Fi up | 240 | 29.5 | 35.1 | +5.6 |
  | X3 | first row after boot | 160 | 24.9 | 27.3 | +2.4 |
  | X3 | Home, idle, four rows | 10 | 24.6..24.9 | 26.3 | +1.4..+1.7 |
  | X3 | File Transfer, Wi-Fi up | 160 | 24.6 | 31.3 | +6.7 |

  The X3 rows are 2026-12-14, a different day and desk, so compare them
  within the board only. So an idle row is within about 2 C of the gauge, and
  a row written with Wi-Fi up is not usable as a board temperature. Read `die_temp_c` together
  with `cpu_mhz` and the screen. The map with BLE has not been measured.

### Cost

One I2C read and one sensor read a minute, with the row
(`src/PowerLog.cpp`). About 10 more bytes a row on the card.

## Charging cannot be turned off in software (X4)

**Read off the board profile, 2026-08-11.** `XTEINK_X4` in
`freeink-sdk/libs/hardware/BoardConfig/include/BoardConfig.h:685-715`:
`batteryAdc = 0` (GPIO0), `batteryChargeStatus = PIN_UNASSIGNED`, and
`NO_GAUGE` -- no fuel gauge, no charger IC on any bus, no charge-enable line.
The charger is autonomous. The only power-related pin the firmware can drive is
GPIO13, the battery MOSFET, and that cuts the whole device (`:709-715`).

Two consequences for every measurement:

- **A reading taken with USB plugged in is worthless.** The ADC on GPIO0 sees
  the charged rail, not a discharge curve.
- **Cutting VBUS also kills USB CDC**, because the ESP32-C3's USB-Serial-JTAG
  needs VBUS. So there is no serial channel during a real power run. That is
  why the instruments above are a card and a radio.

An inline USB meter measures the whole system *including* charging, so it
answers "what does the wall pay", not "what does the map cost". Only a
battery run answers the second.

### Plugged in, X4 sawtooths: the system runs off the cell and the charger tops it up

**Observed by the maintainer on the device and confirmed in run 1's own data,
2026-08-21.** Left on USB, X4 charges to 100 %, drifts down to about 90 %,
recharges, and repeats. Run 1's boot 3 -- 8.5 hours plugged in -- has it in the
`batt_mv` column (`docs/power-runs/run1-2026-08-15.csv`, parent repo)
**[measured]**:

| | Voltage | Percent |
|---|---|---|
| Troughs | 4034-4067 mV | 89-92 % |
| Peaks | 4165-4224 mV | 92-99 % |

**Period: the fall takes about 140 minutes, the refill 7-25 minutes.** So the
charger returns in a quarter of an hour what the system spent 2.3 hours draining,
which puts the charge current an order of magnitude above the load.

**What it proves, and it contradicts an assumption made a few hours earlier on
this page: there is no load sharing.** With USB attached the system is fed from
**the cell**, not from VBUS -- otherwise the pack could not fall at all. The
charger is an independent top-up loop, which is consistent with the board having
no charge-enable line and no charge-status pin (previous section).

Three consequences:

- **A voltage rise mid-run is this, not an error.** It is why any analysis has to
  cut on a sustained rise before fitting (`docs/power-runs/README.md`, and
  `tools/powercsv.py`'s `RISE_THRESHOLD_MV`).
- **The percentage swing is not 10 % of the pack.** `batt_pct` on X4 is
  voltage-derived and then smoothed with a 9/10 EMA, so a 190 mV swing near the
  top of the curve reads as 99 -> 89 %. The charge actually moved is whatever
  190 mV is worth up there, which nobody has measured.
- **It sets what a USB meter can do.** See below.

### Except once charging has terminated: the no-teardown comparison (2026-08-21)

**The case the paragraph above does not cover.** With the cell **full and the
charger terminated**, the charging term goes to roughly zero and what the USB
meter sees is the system. X4 cannot report that state -- no charger IC, no gauge,
no charge-status pin -- but **the meter can**: the current stops decaying and
settles.

Why this matters enough to write down: every meter route on X4 otherwise requires
**opening the device** to reach the cell, since the only alternatives are a shunt
in series with the battery or replacing the battery with a source-meter. That is a
teardown of the daily driver, which is a decision about owning a lab unit rather
than a decision about instruments.

What this route can and cannot do:

- **It cannot give absolute milliamps at the cell.** The reading is current at
  5 V into a converter, not current out of a 3.8 V pack, and the converter's
  efficiency has never been measured **[open]**.
- **It can give differences between states**, because that efficiency is
  approximately common to both halves and cancels in the difference. Which is
  exactly the thing the voltage slope cannot do inside the plateau.
- **Correction, same day: it does not do it in minutes.** That claim was written
  before the sawtooth above was understood. X4 runs off the cell while plugged in,
  so during the ~140-minute fall the charger is off and **the USB meter reads
  almost nothing**. The usable quantity is the meter's own **mAh accumulator over
  one whole cycle**, and a cycle is long -- and gets longer as the state gets
  cheaper, since it is set by how long the load takes to drain the recharge
  threshold. 65 mAh at 8 mA is eight hours.
- **Correction again, and this one narrows it further.** "A direct measure of
  charge consumed" was still too strong. The objection that produced it: *a USB
  meter tells you how hard the thing is charging, not what it consumes.* For an
  instantaneous reading that is exactly right -- during the 140-minute fall it
  reads near zero while the device is drawing the whole time.

  What rescues it is **conservation over a closed cycle, not measurement of the
  load**. If a cycle starts and ends at the same state of charge, the charge the
  charger put in equals the charge the system took out, because the cell is a
  ledger that has to balance. Consumption is in the number for that reason and no
  other.

  Three things contaminate it, and the first is the serious one:

  - **The charger's and converter's own quiescent draw.** It is paid out of USB
    for the whole fall, while nothing is being charged. So the reading is
    *consumption plus an overhead proportional to elapsed time*. If that
    quiescent is a few milliamps and the state under test is 8 mA, it is not a
    correction, it is a comparable term.
  - **5 V in, ~4 V out.** Compare **Wh**, not mAh: energy is the quantity that
    converts, and the charge path's efficiency lives inside it.
  - **A cycle does not return to exactly the same place.** Run 1's peaks were
    4207, 4224, 4181, 4174, 4222 and 4165 mV -- so a single cycle carries an
    error from wherever it happened to stop. Several cycles average it out.

  **So the honest claim.** The meter does not answer "what does the map cost". It
  answers "how much more does the map cost than observation mode", because the
  time-proportional overhead is common to both and cancels in the difference --
  the same structure as alternation, and free of the plateau problem. Absolute
  consumption stays **[open]** until something measures at the cell.
- **The conversion factor is derivable once**: read one state whose
  battery-side slope is already known (connected at 80 MHz, 25.6 mV/h) and the
  ratio follows.
- **It cannot touch deep sleep or the board floor.** Microamps under a
  converter's own quiescent draw, with a charger that periodically wakes to
  top off, are not reachable. Experiment 1 still needs a meter at the cell and
  therefore still needs the teardown.

Two things the meter will show that are not findings: a **top-off step** when the
charger restarts as the cell settles, and the device being in a slightly different
state with VBUS present (USB CDC up, and a USB state change requests a redraw --
`src/main.cpp`, `gpio.wasUsbStateChanged()`).

**Verified: nothing yet.** This is arithmetic and a mechanism, not a measurement.
And it is **not certain to work** -- it rests on four assumptions, each of which
fails in its own way:

1. **That charging actually terminates.** A charger that cycles instead -- top up,
   stop, top up again -- gives a sawtooth rather than a settled value. Not fatal:
   the average over **whole cycles** is still the system's draw. Fatal if someone
   reads a single point off the sawtooth and calls it a number.
2. **That the system runs off VBUS while plugged in.** Without load sharing the
   system draws from the cell and the charger refills it in parallel, and the two
   are not separable in one reading except by that whole-cycle average. X4's power
   path is not documented here, and the firmware cannot help: `batteryChargeStatus`
   is `PIN_UNASSIGNED` and the charger is autonomous (previous section), so nothing
   on the device can report which phase it is in.
3. **That converter efficiency is common to both states.** The weakest one.
   Efficiency varies with load and the converter's own quiescent draw is a constant
   added term, so a difference measured at 5 V is **not** a difference at the cell
   times a constant. At single-digit milliamps -- exactly the range in question --
   that error can be large in relative terms.
4. **That the device behaves the same with VBUS present.** It does not: USB CDC is
   enumerated and drawing, and a USB state change requests a redraw. What is
   measured is "state plus CDC", not the state.

**The test that settles it, and its pass criterion.** Measure a state whose
battery-side number is already known -- connected at 80 MHz, 25.6 mV/h -- then a
second known state, and compute the 5 V-to-cell factor from each.

- **Pass:** both states give the same factor within a few percent. The method
  works, and that factor converts every future USB reading.
- **Fail:** the factors differ. Assumption 3 has broken, and the meter gives the
  *ordering* of states and rough magnitudes, not numbers. Still useful -- ordering
  is what half the open questions need -- but it must not be written down as mA at
  the cell.

Until that test has been run, a USB-side number in this file is labelled as such.

## The header's charging bolt: X4 Pro and T5 S3 Pro read a status pin, not VBUS

**Read off the code and confirmed on X4 Pro hardware, 2026-09-18.** The header
battery icon's lightning bolt (`BaseTheme::fillBatteryIcon`,
`src/components/themes/BaseTheme.cpp:128-153`) is driven by
`HalGPIO::isUsbConnected()`. Before this date, `isUsbConnected()`
(`lib/hal/HalGPIO.cpp:301-318`) returned `false` unconditionally whenever
`BoardConfig::ACTIVE.usbDetect` was `PIN_UNASSIGNED` -- true for both X4 Pro
(`BoardConfig.h:1537`, "GPIO10 is a candidate, unconfirmed") and T5 S3 Pro
(`BoardConfig.h:1199`). So the bolt never showed on either board, on any
charge state, ever.

**Fix**: when `usbDetect < 0`, fall back to `BatteryMonitor::isCharging()`
(`lib/hal/HalGPIO.cpp:312-333`), which already picks the right per-board
source -- a charger IC's status register, a gauge's `Current()` sign, or a
`/STAT` pin. On X4 Pro that source is GPIO21, the CW2017 gauge board's
charge-status line (`BoardConfig.h:1530-1535`: "Charger STAT on GPIO21,
ACTIVE-HIGH ... stock's `Cw2017PowerHal` ... reports the raw level as
'charging'"). This is the same fallback CrossPoint upstream already ships in
its own `isUsbConnected()` (read at their current `main`, not our pin, per
the read-upstream-at-main rule) -- reimplemented against our
`BoardConfig`/`BatteryMonitor` shapes, not copied.

**The caveat, confirmed on X4 Pro hardware the same day.** A charge-status
pin answers "actively charging", not "USB present" -- the two differ whenever
the charger stops charging while USB stays attached. Two real cases:

- **Charge termination at 100 %.** Flashed and screenshotted on X4 Pro
  (`docs/device-shots/2026-09-18-x4pro-charging-icon-v2-check.png`, parent
  repo) at 100 % SoC, USB attached: the bolt does not show. This is the
  charger correctly reporting charge-complete, not a bug -- and it is
  electrically indistinguishable from USB being physically absent, so no
  bolt is provable at 100 % without genuinely discharging first. A 2-minute
  and a 7-minute softAP load test (File Transfer -> Create Hotspot, forcing
  extra draw) both failed to move the SoC or the bolt -- the charger + cell
  absorb that load without dropping below float, so a positive read needs a
  real drop in cell voltage, not a brief extra load.
- **T5 S3 Pro's dev workflow of disabling the charger on purpose**, to
  measure battery-only current draw with USB still attached for a serial
  link. Same electrical shape, different cause. **Not a regression**: T5 S3
  Pro's `usbDetect` was already `PIN_UNASSIGNED`, so `isUsbConnected()` was
  already unconditionally `false` in this exact scenario before the
  fallback existed. The fallback only turns the genuinely-charging case from
  a false negative into a correct positive; it does not change the
  charging-disabled-for-dev case at all.

**Verified, both directions, both boards, 2026-09-18.** Code path traced end
to end (`readGaugeCharging()`,
`freeink-sdk/libs/hardware/BatteryMonitor/src/BatteryMonitor.cpp:269-292`,
confirms X4 Pro's CW2017 always reports `known=false`, so `isCharging()`
falls through to the GPIO21 read at `BatteryMonitor.cpp:501-506`).

- **X4 Pro, negative case**: flashed, boots clean, no regression. **Positive
  case confirmed by the maintainer**: unplugging USB on the Home screen
  changed the icon at once. The 100 %-plugged-in case above stayed
  unprovable by design (charge-complete and USB-absent are the same
  electrical signal), so this is the real test the caveat called for.
- **T5 S3 Pro, both cases, confirmed against the raw register.**
  `CMD:CHARGE` reads the BQ25896 directly (`main.cpp`, gated
  `ENABLE_BATT_CMD`/`ENABLE_CHARGE_CMD`, devel-only). At 89 % SoC, USB
  attached, it read `chrg_stat=3` ("charge termination done") and the icon
  showed no bolt -- register and icon agree. `CMD:CHARGE OFF` then
  `CMD:CHARGE ON` restarted the charge cycle (a documented use of that
  command, meant for bench measurement): `chrg_stat` moved to `2` ("fast
  charging"), and the very next screenshot
  (`docs/device-shots/2026-09-18-t5s3prob-charging-positive-zoom.png`,
  parent repo) shows the bolt lit inside the battery outline. This is a
  register-level positive, not an inference from a screenshot alone.
- **Map screen repaint gap, found by the maintainer testing X4 Pro's
  positive case.** The map's `updateHeaderStatus()`
  (`src/activities/map/MapActivity.cpp:1640-1789`) only repainted the
  battery on the minute tick or a destination change --
  `"charge moves slowly enough that it has never earned a repaint of its
  own"` was true only because `isCharging()` had been hardcoded `false` on
  these boards until this fix, so the state never actually flipped while
  the map was up. Home already repaints every frame, so it looked fine
  there and stale on the map. Fixed by adding `chargingChanged` as an
  immediate whole-row trigger, same class as a destination appearing/
  disappearing, rather than folding it into the rate-capped BLE
  `structural` bucket (which does not reach the battery). Confirmed by the
  maintainer on X4 Pro hardware after the fix: "perfektne, funguje."

`fix/x4pro-charging-icon` branch, commits `65403ac7` (the fallback),
`664808f6` (the map repaint fix). Flashed and confirmed on X4 Pro and T5 S3
Pro (board B).

## First real-draw numbers: two rides

**Measured on hardware, 2026-08-07, real rides, not a bench measurement.**
Both at the spec sheet's 650 mAh nominal capacity, map screen up and a phone
connected the whole time:

| Ride | Log | Duration | Battery drop | Implied avg draw |
|---|---|---|---|---|
| 1 | `docs/rides/explorink-gps-20260807-142303.jsonl` (parent repo) | 34 min | 4% = 26 mAh | ~46 mA |
| 2 | `docs/rides/explorink-gps-20260807-173058.jsonl` (parent repo) | 46.6 min | 2% = 13 mAh | ~17 mA |

Neither is a clean isolated sample of the plan's "Map screen, phone connected,
fix every 10 s" row (`optimization/07-power-and-lifecycle.md`, step 1): both
event logs show tile autosync running mid-ride (ride 1: `fetch_start`/
`fetch_end` x2, `xfer_in` x8; ride 2: same pattern plus three BLE
disconnect/reconnect cycles, `connect_timeout` x3), so part of each draw is
transfer and radio churn, not just the idle-between-fixes case the plan wants
isolated. The two numbers also disagree with each other (46 mA vs. ~17 mA) for
what should be a similar activity mix, which is itself evidence the
phone-reported percentage is too coarse to derive a precise mA number from --
treat both as ballpark, not a settled draw figure.

**Not verified**: the phone's percentage step size (a 2% read could be
anywhere in 1.5-2.49%, which alone accounts for real spread at this
resolution), the X4's actual capacity vs. the 650 mAh spec number, and
whether the battery's discharge curve is linear enough at this state of
charge for the mAh math above to hold. A bench measurement with an inline
meter (the plan's step 1) is still the number to trust over either of these.

## The T5 S3 Pro's first ride: 131 mA, and the panel is not the reason

> **Corrected 2026-09-04, twice.** The ride drew **134.8 mA**, not 131 -- the
> older figure counted a gauge step the boot did not measure. And the frontlight
> was **~18 to ~43 mA of it, not ~8**: a frontlight-off ride the next day
> measured a 43 mA difference, and how much of that is the light rather than a
> GNSS rail that may have changed state between the runs is unresolved. The title keeps its number because five docs cite this section by
> name. See "The frontlight is tens of milliamps, not 8".

**Measured on hardware 2026-09-03**, one ride, map screen up, phone connected,
frontlight at 40 %, GNSS enabled by the rider. Build `0.2.0-t5s3pro`. The log is
boot 55 of the device's `power.csv`, pulled over the web server
(`GET /download?path=/explorink/power.csv`).

**This is the first device in the project with a real fuel gauge on the ride**,
so it is the first ride whose draw does not come from a voltage slope. That
changes what the numbers mean, and it is why this section does not just add a
row to the scoreboard.

| | |
|---|---|
| Duration | 191.3 min (3.21 h), 193 rows |
| SoC, BQ27220 at `0x55` | 100 % -> 72 %, **-28 %** = **420 mAh** of the 1500 mAh nameplate |
| Voltage | 4048 -> 3832 mV (-216 mV) |
| **Average draw** | **134.8 +/- 1.5 mA**, about 519 mW at 3.85 V. Read 131 until 2026-09-04, when the endpoint counting error was found |
| Full to flat at that rate | **11.1 h** |
| Of which the frontlight at 40 % | **~18-43 mA, 13-32 %** -- measured by difference 2026-09-04; the range is an unresolved GNSS rail, see "The frontlight is tens of milliamps, not 8" |
| BLE | connected 183 of 193 rows (`ble=2`) |
| Panel busy | 23.8 min = **12.4 %** of the ride |
| Refreshes | 1574: `ref_full` **0**, `ref_half` 3, `ref_fast` 159, `ref_window` 1412 |
| Refresh rate | 8.2/min, about 905 ms panel busy each |
| CPU | 240 MHz 7.8 %, 80 MHz 92.3 % |
| Loop | busy 18.2 %, `loop_max_ms` **5278** |
| Heap | 119-121 kB throughout, min 108.7 kB -- no leak |

No crash during the ride. Both `crash_report.txt` files on the card are from
other, shorter boots (uptime 29.8 min and 14.7 min).

### `ref_full` is 0 because the map has no full-refresh path

The rider reported "frequent partial and full refreshes at z2". The counters say
zero full refreshes in 3.2 hours. Both are right, and the counters are not
missing a path: `MapActivity` only ever asks for `FAST_REFRESH`, with
`HALF_REFRESH` on an entry clean (`src/activities/map/MapActivity.cpp:4831`,
`:5326`, `:5764`). Three half refreshes is three entries into the map.

What the rider saw is in the next section: on this board a `ref_window` is a
full-screen operation.

### The draw does not follow the work, and two instruments disagree about that

The ride has quiet stretches and busy ones. Split it:

| Window | Panel | 240 MHz | `ref_window` | mV/h | mA from SoC |
|---|---|---|---|---|---|
| quiet, 5700-7000 s | 4.1 % | 0.1 % | 2.38/min | **-27.2** | **128.6** |
| busy, 7900-9100 s | 17.3 % | 6.5 % | 10.30/min | **-92.1** | **141.9** |
| busy, 600-2400 s | 13.3 % | 13.7 % | 8.36/min | **-96.7** | **123.8** |
| whole ride | 12.4 % | 7.8 % | 7.36/min | -66.2 | 131.7 |

mV/h is a least-squares slope over the rows in the window. mA is `dPct/100 *
1500 mAh` over the window's duration.

Panel work swings **4x** and the gauge's SoC barely moves (129 against 142 mA).
The voltage slope swings **3.4x** over the same windows. One of the two is
wrong about this ride.

**The gauge is the one to believe, and the reason is in the shape of its
output.** Its SoC steps one percent every 6-7 minutes, metronomically, for the
whole ride, while mV/h is anything from -27 to -97 in the same stretches. A
voltage-derived SoC would have tracked the voltage. This one does not, so it is
integrating charge, not reading a curve -- which is what a BQ27220 with a sense
resistor is for.

That makes the steep busy-window slopes **IR sag under panel bursts**, not
faster discharge. The +1.2 mV/min recovery at 9019 s, right after a busy
stretch ends, is the same effect relaxing.

**So the drain is a large constant load, and the panel and CPU ride on top of it
for at most ~10 %.** That inverts the working assumption for this board.

**The limit on this.** One ride, one device, and the gauge's own profile is
probably not learned: it reported 100 % at 4048 mV, where a full LiPo is 4200.
So the 420 mAh figure carries the nameplate assumption plus an unlearned gauge,
and the -216 mV of voltage movement is what independently supports "about a
quarter of the pack". Treat 134.8 mA as good to maybe 20 %, and the *constancy*
as the finding rather than the value. **The 2026-09-04 walk narrows that:** two
rides on the same nameplate assumption and the same unlearned gauge differ by
43 mA, and a difference between two runs of one instrument does not carry the
instrument's absolute error. What that difference is *made of* is a separate
question, and it is the open one.

### Where the 131 mA is not

| Item | mA | Confidence |
|---|---|---|
| Frontlight at 40 % | **~18-43** | **[measured by difference]** 2026-09-04 -- two runs of one instrument, with the frontlight state attested by the maintainer rather than logged. Not the same confidence as a single direct reading. The range is the unresolved GNSS rail. Was `~8`, an `[arithmetic]` guess that assumed duty is linear in current. It is not. See "The frontlight is tens of milliamps, not 8" |
| ESP32-S3 at 80 MHz, no light sleep | ~22-25 | **[open]**, datasheet not read |
| BLE connected, 30 ms interval | ~10-20 | **[open]** |
| L76K tracking, if the rail was up | ~20-25 | **[open]** -- the 7.6 mA figure in this file is the MIA-M10Q's, not the L76K's |
| SX1262, held in reset | ~0 | reset is asserted before the rail goes up |
| PSRAM, mounted SD, panel PMIC | ? | **[open]**, nobody has attributed it |
| **Known items** | **~95-115** | was ~70-80 before the frontlight was measured |
| **Measured** | **135** | |
| **Unattributed** | **~20-40** | was ~50-60 |

Two things that fall out of that table.

**The frontlight is 32 % of the ride's draw** (corrected 2026-09-04; this
paragraph read "6 %" and said the vendor number was confirmed). The 6 % came
from the `[arithmetic]` row above, not from a measurement, and a frontlight-off
ride the next day put the real cost at ~18 to ~43 mA. The board doc's "a night
ride is affordable on this board" rests on the same vendor number and has to be
reweighed (`../../docs/devices/lilygo-t5-s3-pro.md`, "The frontlight costs about
20 mA"). See "The frontlight is tens of milliamps, not 8".

**The panel PMIC is not a constant load.** `epdPowerOn()` and `epdPowerOff()`
cycle the TPS65185 rails around each refresh and do not leave them up
(`freeink-sdk/libs/hardware/BoardT5S3/src/LilyGoT5S3LgfxConfig.cpp:85-150`).
**[read-off-code, not measured]** So the ~50 mA is somewhere else.

**The GNSS/LoRa rail was probably up for the whole ride whatever the settings
said**, which would put the receiver in the budget: one expander pin gates both
parts, nothing calls `BoardT5S3::begin()`, so `disableGpsLora()` has never run
on this board and the PCA9535 latches whatever was last written to it until it
loses power (`gnss.md`, "The power rail is shared with the LoRa radio"). That is
T-244 in the parent repo's `docs/TODO.md`, and this ride is the first
measurement it has a claim on.

### Against the X4

| | X4 | T5 S3 Pro |
|---|---|---|
| Cell | 650 mAh | 1500 mAh (2.3x) |
| Map connected, measured draw | ~44 mA | **134.8 mA (3.1x)**, frontlight 40 % |
| Map connected, frontlight off | n/a, no frontlight | **91.3 mA (2.1x)** |
| Map open, full to flat | ~14.6 h | **11.1 h** lit, **16.4 h** dark |

**A 2.3x bigger cell and a shorter ride** -- and with the light off, a longer
one, 16.4 h against 14.6. Half the gap this comparison originally showed was the
frontlight, which the X4 does not have at all. The X4 figure is this file's "The
state-3 baseline: ~45 mA over 11.5 hours"; it comes from a voltage slope on a
board with no gauge, so the two columns are not the same instrument and the
ratio is a ballpark rather than a measurement.

### What this ride could not answer, and what the next one will

The log has no column for the frontlight duty, none for the GNSS rail, and none
for current. So nothing in it can separate the constant load into parts, and the
gauge-against-voltage disagreement above had to be settled by argument rather
than by reading.

The fix is small and the gauge is already on the bus: log register `0x0C`. See
"The BQ27220 already reads current, and throws it away" below. T-250.

**And the GNSS half of the ride has an answer, which the budget above has to
carry.** `mapGnssPosition` was 0, left over from the BLE regression run of
2026-09-02, so the map drew from the phone and the firmware never opened the
receiver's UART (`gnss.md`, "What a ride with the setting off costs the power
log", and `gnss-to-map-plan.md` for the cause and the Settings row that now
makes it visible). **That does not remove the L76K from the budget.** The rail
is an expander pin that latches until it loses power and nothing on this board
calls `disableGpsLora()`, so the receiver may have been powered and tracking the
whole ride with nothing reading it. Powered-but-unread is the most expensive
state it has, and no column in this log can tell it from powered-off.

## The frontlight is tens of milliamps, not 8

**Measured on hardware 2026-09-04.** A 5.26 h walk around Barcelona, map up,
phone connected, **frontlight off all day**, same build `0.2.0-t5s3pro` as the
2026-09-03 ride. **91.3 +/- 0.6 mA.**

That `+/- 0.6` is **precision, not accuracy**: it is gauge-step timing only. The
absolute figure still carries the nameplate-capacity assumption and an unlearned
gauge, which this file elsewhere calls good to maybe 20 %. A **difference**
between two runs of one instrument does not carry that error; a single value
does. The ride the day before, same device, same
screen, same build, **frontlight at 40 %**, drew **134.8 +/- 1.5 mA**.

**The difference between the two runs is ~43 mA**, and the frontlight's own
share of it is **~18 to ~43 mA** -- see "The rail is not provably identical"
below for what takes the rest. The table above priced the frontlight at ~8 mA
from LilyGo's "~20 mA at full current" scaled linearly to 40 %. That estimate
was marked `[arithmetic]` and it was wrong by 5x. The measured cost is also more
than **twice the vendor's full-current figure, at less than half brightness**.

| | 2026-09-03 | 2026-09-04 (walk) | 2026-09-04 (before the walk) |
|---|---|---|---|
| Boot in `power.csv` | 55 | 78 | 77 |
| Frontlight | **40 %** | **off** | **off** |
| Duration | 3.21 h | **5.26 h** | 0.82 h |
| Draw | **134.8 +/- 1.5 mA** | **91.3 +/- 0.6 mA** | 92.2 +/- 4.5 mA |
| Runtime from full | 11.1 h | **16.4 h** | 16.3 h |
| Panel busy | 12.35 % | 4.77 % | 11.07 % |
| Refreshes/min | 8.2 | 2.9 | 7.1 |
| BLE | connected | connected | connected |

### Why the panel is not what changed

Boot 77 is the control. It ran **the same day** as the walk with the frontlight
off, and it carries **the same panel load as the 2026-09-03 ride** -- 11.07 %
against 12.35 % panel busy, 7.1 against 8.2 refreshes a minute. It drew
**92.2 mA against that ride's 134.8**.

And boots 77 and 78 bracket the panel from the other side -- but **not to
0.9 mA**, which is what this paragraph claimed until 2026-09-04. Boot 77 is
92.2 mA **+/- 4.5**, because 4 gauge steps in 0.65 h is all it has. So the pair
does not show that 2.3x the panel work costs 0.9 mA; it shows it costs **less
than the measurement can resolve, and the bound is about 5 mA**, roughly 5 % of
the draw. Still small, and not zero. What it does rule out is the panel carrying
a 40 mA difference.

That is the same conclusion the 2026-09-03 ride reached from one ride's internal
variation, now with a between-ride control instead of an argument.

### How the mA is counted, and why the older number moved

The BQ27220 reports state of charge in whole percent. Differencing the first and
last row of a boot counts **the step the device booted into**, which it did not
measure -- the pack was already partway through that percent when the boot
started. That biases a short boot high.

So every mA here counts **from the first row of the second step to the first row
of the last**, which measures only whole steps:

```
boot 55: 99 % -> 72 %, 27 steps in 3.005 h -> 134.8 mA
boot 78: 90 % -> 59 %, 31 steps in 5.092 h ->  91.3 mA
```

That is why the 2026-09-03 ride now reads 134.8 where this file said **131**.
Same log, same gauge, one fewer counting error; 131 was inside the endpoint
method's own error bar.

### What this does to the budget

With the frontlight off, 91.3 mA measured:

| Item | mA | Confidence |
|---|---|---|
| ESP32-S3 at 80 MHz, no light sleep | ~22-25 | **[open]**, datasheet not read |
| BLE connected, 30 ms interval | ~10-20 | **[open]** |
| L76K tracking, if the rail was up | ~20-25 | **[open]** |
| **Known items** | **~52-70** | |
| **Measured** | **91.3** | |
| **Unattributed** | **~21-39** | |

**The residual is the same from both ends.** Add the measured frontlight back
and the frontlight-on ride reads 52-70 + 43 = 95-113 known against 134.8
measured, leaving ~22-40 unattributed. Two rides, two frontlight states, the
same ~20-40 mA nobody can name. That is now what T-250 is about; the frontlight
half of it is answered.

### Why the vendor number may be low -- all [open]

- **Not two channels** -- ruled out. This board's frontlight is **warm only, one
  PWM pin, `GPIO11`** into the `PT4103B23F` (`../../docs/devices/lilygo-t5-s3-pro.md`).
  Warm plus cool on `GPIO8`/`GPIO9` is the **X4 Pro**, a different device
  (`../../docs/device-fit.md`, the frontlight row). So the vendor's ~20 mA cannot
  be a per-channel figure being doubled.
- **"40 %" may not be 40 % duty.** It may be a step index into a table.
- **The measurement is on the cell, the vendor's is on a rail.** `PT4103B23F` is
  a boost LED driver; what it draws from a 3.9 V cell is its output current plus
  conversion loss, not the LED current.
- **Duty need not be linear in current** for a boost driver, whichever dimming
  scheme it uses.

Settling this needs no ride: `CMD:BATT` reads the gauge directly, so a bench run
of off / 40 % / 100 % with nothing else changed and **USB unplugged** prices all
three. T-250 in the parent repo's `docs/TODO.md`.

### What this measurement rests on, and what it does not

**The frontlight state is not in the log.** No column carries it. That both
rides differed only in the frontlight is **the maintainer's own statement**, made
2026-09-04, not something this file can check. It is the load-bearing input.

**The two runs are not proven to be the same binary.** This is the strongest
objection to the whole section. The `build` column is `TRAILINK_VERSION`, a
version string: both runs read `0.2.0-t5s3pro` and neither records a commit. The
walk's is known only from a coredump the crash session decoded that evening --
`gnss-settings-row` @ `6b34fb69`, compiled 09-03 22:12
(`../../docs/crashes/2026-09-04-map-exit-restart/`). The ride's is unrecorded.

`PowerLog.h` says the `build` column is "the only thing that makes two runs
comparable". **It is not, and this is the run that proves it.** Make it carry a
commit. Folded into T-250.

**Two candidate differences were checked, and neither takes the finding down.**

- **The BLE connection interval.** `df62de7b` (09-03 16:08) pins the link at one
  interval, **15 ms**, where it previously asked for 12-24 units and the central
  answered 24 (**30 ms**). The walk's build carries it. If the ride's did not,
  the walk ran the *costlier* link and still came out 43 mA lower -- which makes
  **43 mA a floor for the difference between the two runs**, not a ceiling.
  (It says nothing about how that difference splits between the frontlight and
  the GNSS rail; that is the section below.) Which side of 16:08 the ride fell
  on is not recorded.
- **"One radio per session"** (`5c8797ab`, 09-03 21:46) never fired. It skips
  `BlePositionServer::begin()` when `mapGnssPosition` is on; BLE was connected
  for the whole walk, so it was off. It does not touch the GNSS/LoRa rail either
  way.

**The rail is not provably identical in both runs, and this was argued wrongly
here on 2026-09-04.** The first version of this section said nothing calls
`disableGpsLora()`. That is true and it is irrelevant: `disableGpsLora()` is not
the function that controls the rail. The rail is raised by `Gnss::start()` ->
`config_.powerEnable(true)` and lowered by `Gnss::stop()` ->
`config_.powerEnable(false)` (`lib/Gnss/src/Gnss.cpp:116`, `:185-186`), wired to
`main.cpp`'s `gnssPowerEnable()` at `src/main.cpp:287`. And
`MapActivity.cpp:2309` states the policy outright: *the receiver comes up with
the map and goes down with it*.

So **any session that opened the map with `mapGnssPosition` on and then left it
dropped the rail.** Twenty-one boots sit between the two measured runs in the
log, and that evening was GNSS work -- the Settings row, one-radio-per-session,
the UTC clock suffix. It is the **most** likely thing to have moved that rail,
not the least.

**What that does to the number.** If the rail was up for the 2026-09-03 ride
(latched from earlier, which is what this file already argues) and down for the
walk (dropped by a clean `stop()` during the evening's work), then the L76K --
`[open]` at 20-25 mA in the budget above -- takes part of the 43.

**So the frontlight costs somewhere between ~18 and ~43 mA.** The uncertainty is
the GNSS rail and nothing else. **Every value in that range is more than double
the ~8 mA this file carried**, so the correction to that figure stands on its
own; the single number 43 does not.

**What is solid:** the gauge is a coulomb counter, both numbers come from it,
both boots ran the same build on the same device, and boot 78 is 31 whole steps
over 5.09 hours -- the longest and tightest discharge measurement in this file.

### The voltage slope lied again, the same way

Within the walk, the 10-minute segments swing 1.7x in voltage slope
(`+29.1 +/- 2.1` mV/h at 3.37 % panel busy, `+50.6 +/- 5.1` at 15.44 %) while
the gauge steps at a flat 90-105 mA across the whole 5 hours regardless of panel
load. Busy stretches sag the cell under load; they do not discharge it faster.

Same artefact as 2026-09-03, reproduced on a longer log. **On a board with a
gauge, read the gauge.** `tools/powercsv.py` in the parent repo fits voltage
slopes and is the right tool for the X4, which has no gauge; on this board its
mV/h columns are IR sag as much as discharge.

## A windowed update costs the same panel time as a fast full refresh

**Derived from run 2's counters, 2026-08-16. Not directly measured per type --
see the limit at the end.**

Nearly every refresh on the map is a windowed one. Run 2, over 13.19 h:

| Type | Count | Share | Static 10:30-20:00 | Driving 20:00-23:50 |
|---|---|---|---|---|
| `ref_window` | 2948 | **95.0 %** | 1138 (98.1 %) | 1809 (93.2 %) |
| `ref_fast` | 153 | 4.9 % | 21 (1.8 %) | 132 (6.8 %) |
| `ref_half` | 0 | 0 % | 0 | 0 |
| `ref_full` | **1 all day** | 0.0 % | 1 | 0 |

`ref_window` is a marker move. `ref_fast` is a viewport reset -- the marker
left the keep-in area and the frame re-centred -- which is why it goes from
2/h standing still to **36/h driving** across tiles.

### The cost does not follow the area

`panel_busy_ms / total refreshes` comes out at **507 ms in every phase**, even
though the type mix differs sharply (98 % window standing still, 93 % driving).
If a windowed update were cheap, the static phase would average lower. It does
not.

Two phases with different mixes give two equations and two unknowns:

```
static:   1138*w +  21*f = 588 000 ms
driving:  1809*w + 132*f = 983 000 ms
```

Solving: **`ref_window` ~= 508 ms, `ref_fast` ~= 490 ms.** A partial update of
a marker patch and a fast refresh of the whole 800x480 panel cost the same
panel time.

So the driver's cost is set by the **waveform's frame count, not by how many
rows changed**. Area is free; the number of refreshes is what is paid for.

### What it means for power and for MapFollow

The panel was busy **119 s per hour** in run 2 (3.31 % of wall), and **95 % of
that time went on marker moves**. Not dominant next to the CPU, but not the
rounding error it looked like after run 1, which saw only 69 refreshes/h
against run 2's 235.

It also inverts a design assumption. "Prefer many small partial moves over one
viewport reset" only saves anything if partial moves are cheaper, and they are
not. `MapFollow::kMaxPartialMoves` and the keep-in margin should be tuned to
minimise the **count** of refreshes, not their size -- a reset that buys many
fixes without a redraw can beat a run of partial moves.

### The limit on this finding

Both equations come from one run, split by a wall-clock time the rider
reported, and both phases share whatever fixed overhead the driver has. The
numbers are consistent across three independent phase splits, which is why they
are quoted, but nothing measured a single refresh of each type directly.

**What would settle it:** the same route driven twice with deliberately
different keep-in margins, so the window/reset ratio changes while everything
else holds. Or a bench run that issues N windowed updates and N fast refreshes
and differences `panel_busy_ms` across each.

**Checked against the split point, 2026-08-17.** The derivation rests on a phase
boundary taken from the rider's report, not from the data, so it was re-solved
for every split between 8.5 h and 10.5 h. `ref_window` came out **507-511 ms**
across all of them -- it barely depends on where the cut goes, because window
updates dominate the counts on both sides. `ref_fast` is softer, 435-497 ms. So
the headline ("both cost about the same; area does not set the price") is
robust; the exact `ref_fast` figure is not.

### On the T5 S3 Pro there is no windowed path at all (2026-09-03)

The X4 finding above holds from the other direction on this board, and harder.
`PanelDriver::displayWindow()` has a default body that **throws the rectangle
away**:

```cpp
// freeink-sdk/libs/display/FreeInkDisplay/src/driver/PanelDriver.h:53
virtual void displayWindow(EpdBus& bus, const uint8_t* fb, const uint8_t* prev,
                           uint16_t x, uint16_t y, uint16_t w, uint16_t h, bool turnOff) {
  display(bus, fb, prev, RefreshMode::Fast, turnOff);
}
```

Exactly one driver overrides it, `Ssd1677Driver` (X4). The T5 S3 Pro runs
`LgfxEpdDriver`, which does not (`LgfxEpdDriver.h:32-49` -- every `override` it
declares, and `displayWindow` is not among them). So the ride's **1412
`ref_window` calls each executed a full-screen `FAST_REFRESH`**, and with the
159 real fast refreshes and 3 half that is 1574 whole-panel operations in 191
minutes. That is what the rider saw at z2, and `ref_full` was 0 the whole time.

**Do not read that as 1412 wasted full redraws.** LovyanGFX's `Panel_EPD` does a
per-pixel diff and skips unchanged pixels
(`freeink-sdk/libs/hardware/BoardT5S3/src/LilyGoT5S3LgfxConfig.cpp:19-25`), so
the pixels driven are already close to what a window would have driven. What is
not skipped is the panel's gate scan.

**And implementing `displayWindow` here would probably buy nothing.** A
row-ranged partial refresh on a parallel EPD does not shorten the scan:
FastEPD's `bbepPartialUpdate` clocks out every row at full width regardless of
the requested range, and the row range only decides which rows get a
non-neutral drive (`fastepd.md`, "Row-ranged partial refresh saves data, not
scan time"). Our own X4 numbers say the same thing from measurement -- window
508 ms against fast 490 ms.

So both boards, two drivers, and an upstream library all agree: **the price is
per refresh, not per pixel.** The lever is the count. 8.2 refreshes a minute to
move a dot is the thing to attack, and it is T-249 in the parent repo's
`docs/TODO.md`.

## BLE modem sleep cuts the draw a third (measured 2026-08-16)

**Measured on hardware, two full-day runs.** `CONFIG_BT_CTRL_MODEM_SLEEP` was
off in this tree, so the BLE baseband stayed powered between connection events
for entire rides. Turning it on (mode 1, main XTAL) is the campaign's first
confirmed saving.

Compared over the **same voltage band both runs covered** (4178 -> 3866 mV) --
whole-run figures flatter the newer run because run 1 continued into the steep
tail below 3748 mV:

| | Run 1, no modem sleep | Run 2, modem sleep |
|---|---|---|
| Time for the same drop | 6.20 h | **9.48 h** |
| Slope | 50.3 mV/h | **32.9 mV/h** |
| Draw at 650 mAh spec | 35.6 mA | **24.0 mA** |
| Refreshes/h | 65 | 122 |
| `loop_busy_ms` | 1.50 % | 5.81 % |

**33 % less draw while doing about twice the panel work and four times the
loop work.** The saving at equal workload is larger than 33 %; these two runs
cannot separate the two effects, and only a static repeat would.

Run 2's second half was a car drive (526 refreshes/h, 21.8 % loop busy) and
still cost 29.9 mA -- less than run 1's *static* 35.6 mA.

Config lives in `platformio.ini`'s `custom_sdkconfig` block. Verify it compiled
in rather than merely requested: `CONFIG_BT_CTRL_SLEEP_MODE_EFF` and
`CONFIG_BT_CTRL_SLEEP_CLOCK_EFF` must read `1` in the generated
`sdkconfig.default`. Those are the values
`BT_CONTROLLER_INIT_CONFIG_DEFAULT` hands the controller.

**What it does not touch:** the CPU. `throttled_ms` was 0.02 % of run 2, so the
map held 160 MHz all day. The CPU is now the largest remaining component, and
an 80 MHz floor is the next thing to try (see "Why 10 MHz breaks BLE").

## What a C3 actually draws asleep, and what light sleep costs with BLE up

**Primary source, read 2026-08-19** from the pinned ESP-IDF on disk (5.5.2.260206,
`~/.platformio/packages/framework-espidf`): its own NimBLE `power_save` example is
a `bleprph` peripheral -- our shape of workload -- and Espressif publishes the
measured currents for it
(`examples/bluetooth/nimble/power_save/README.md:130-141`; same table in the
[GitHub copy](https://github.com/espressif/esp-idf/blob/release/v5.5/examples/bluetooth/nimble/power_save/README.md)).

| ESP32-C3, BLE peripheral | Current |
|---|---|
| modem sleep, no light sleep | 12 mA |
| light sleep, **main XTAL** as BLE low-power clock | **2.3 mA** |
| light sleep, **external 32.768 kHz crystal** | **140 uA** |

Three things this settles.

- **The 32.768 kHz crystal is worth 16x on the parked floor** -- 2.3 mA is about
  ten days on the 650 mAh cell, 140 uA is months. **And the X4 cannot have it**,
  for a reason found 2026-08-19 and written up in the next section. So the X4's
  parked ceiling is the 2.3 mA column plus the board's own floor; the 140 uA
  column is a requirement for a future board, not an option for this one.
- The datasheet's 130 uA light-sleep figure (Table 5-9) is the **no-BLE** number
  and does not apply to any state this firmware wants.
- It cross-checks our own scale: 24.0 mA measured at 160 MHz with the radio up
  (run 2, `power-plan.md`) sits on the datasheet's 16-21 mA modem-sleep active
  band plus board overhead.

**What that row actually measures**, because it is easy to over-read: the example is
`bleprph`-derived, so it is a **connectable peripheral advertising and not
connected**, at NimBLE's fast default interval, with DFS 160/80/40, tickless light
sleep, MAC and baseband powered down, on an Espressif devkit. Vendor-typical, not a
specified figure -- no measurement date or hardware is given.

Two caveats before quoting 2.3 mA as our parked floor. A devkit is not this board:
everything above is the **SoC** term and the board's own floor sits on top, unpriced
(next section but one). And **the example's CPU is idle**, while ours is not: a 10 ms
loop, roughly a hundred ladder ADC reads a second, and `preventAutoSleep()` true for
the whole ride ("Where the power goes on the map screen"). So 2.3 mA is the floor of
a firmware that has **also** parked its own main loop, which is design work S2 has
not done yet.

## `CONFIG_PM_ENABLE` alone saves nothing while the radio is up

**Read off the pinned ESP-IDF source 2026-08-19. Not yet met on hardware, and the
point is not to meet it.**

With `CONFIG_BT_CTRL_LPCLK_SEL_MAIN_XTAL=y` -- what this tree sets
(`platformio.ini:160`) -- the controller **forbids light sleep for the whole time
Bluetooth is enabled**, unless one further option is set:

1. `s_lp_cntl.no_light_sleep = 1` is set when the low-power clock is the main
   XTAL and `CONFIG_BT_CTRL_MAIN_XTAL_PU_DURING_LIGHT_SLEEP` is **not** defined
   (`components/bt/controller/esp32c3/bt.c:1707-1710`) -- and equally when an
   external 32 kHz crystal was selected but not detected (`:1698-1700`).
2. That flag makes the controller create and hold an `ESP_PM_NO_LIGHT_SLEEP`
   lock for as long as it is enabled, with exactly one warning line:
   `light sleep mode will not be able to apply when bluetooth is enabled.`
   (`bt.c:1755-1759`).
3. With the option defined, the main crystal is kept powered through light sleep
   instead (`esp_sleep_pd_config(ESP_PD_DOMAIN_XTAL, ESP_PD_OPTION_ON)`,
   `bt.c:1720-1722`). That is what the 2.3 mA above pays for.

So a build with `CONFIG_PM_ENABLE=y` and tickless idle but without the PU option
compiles, boots, runs, holds its link -- and light-sleeps **never** while the map
screen is up. The symptom would read as "light sleep does not help on this chip",
which is the wrong lesson to learn from a day-long run.

Kconfig dependencies worth knowing before writing any of this
(`components/bt/controller/esp32c3/Kconfig.in:410-433`): the PU option
`depends on ... && FREERTOS_USE_TICKLESS_IDLE`, so tickless idle is mandatory,
not an optimisation; and `BT_CTRL_LPCLK_SEL_EXT_32K_XTAL` `depends on
RTC_CLK_SRC_EXT_CRYS || RTC_CLK_SRC_EXT_OSC`, so moving to the crystal means
moving the RTC clock source too. The same Kconfig also rules out the internal
oscillator for our use in as many words: the 136 kHz RC's accuracy "is a lot
larger than 500ppm which is required in Bluetooth communication, so don't select
this option in scenarios such as BLE connection state" (`:418-423`).

The full option set, and where the plan for it lives:
[`power-idle-sleep.md`](power-idle-sleep.md).

## The X4 cannot have a 32.768 kHz crystal: GPIO1 is already the button ladder

**Read off Espressif's register header and our own driver, 2026-08-19. This
answers a question that had been marked BLOCKING since 2026-08-15, with no flash
and no meter.**

On ESP32-C3 the 32 kHz crystal pins are not a wiring choice. They are fixed in
silicon, one to one:

```
#define IO_MUX_GPIO0_REG   PERIPHS_IO_MUX_XTAL_32K_P_U
#define IO_MUX_GPIO1_REG   PERIPHS_IO_MUX_XTAL_32K_N_U
```

(ESP-IDF `components/soc/esp32c3/register/soc/io_mux_reg.h:96-97`.) A 32.768 kHz
crystal can therefore only be soldered across **GPIO0 and GPIO1**, nowhere else.

**GPIO1 on the X4 is the button ADC ladder.** `BUTTON_ADC_PIN_1 = 1` and
`BUTTON_ADC_PIN_2 = 2`
(`freeink-sdk/libs/hardware/InputManager/include/InputManager.h:67-68`), read with
`analogRead()` for every button press on any board whose `inputStyle` is
`XteinkAdcLadder` -- which the X4's profile is
(`freeink-sdk/libs/hardware/BoardConfig/include/BoardConfig.h:687`). Those buttons
work, on hardware, every day.

And **GPIO0 is the X4's battery ADC**: `batteryAdc = 0` in the profile literal
(`BoardConfig.h:695`, the field after `InputPins` per the struct order at
`:559-565`), the board has `NO_GAUGE` so `BatteryMonitor` reads that pin with
`analogReadMilliVolts()`, and `batt_mv` produced sane rows across an 11.5 h run
(`power-plan.md`, run 1). So **both** crystal pins carry live, hardware-verified DC
analog functions.

**The mechanism, corrected twice.** This section first argued that a crystal would
load the ladder and the buttons would stop working. Wrong: a quartz crystal is a DC
open circuit and would not measurably disturb a DC resistor divider.

**The argument that does not need any electronics** is stronger, and it is the one to
rely on. `XTAL_32K_P`/`XTAL_32K_N` and the ADC are **two analog functions of the same
two pads**. Enabling the 32 kHz oscillator takes GPIO0 and GPIO1 for the crystal, so
the button ladder and the battery reading stop working -- whatever is or is not
soldered on the board. **[read]** So the conclusion holds in the form the power work
needs: **no usable 32 kHz clock exists on X4**, and buying one would cost the buttons
and `batt_mv`.

The electrical half -- that a kilo-ohm ladder network would in any case kill a
microwatt oscillation -- is **[assumed]**: nobody has seen this board's resistor
values. It is not load-bearing and is kept only because it explains why a fitted
crystal would not work even if the firmware left the pads alone.

So what is proven is **functional absence**, which is all the power work needs. Physical
absence is neither proven nor relevant.

**The one-pin loophole is closed too.** There is also an *external oscillator*
mode, which needs only `XTAL_32K_P` -- GPIO0 -- and leaves GPIO1 alone
(`components/soc/esp32c3/include/soc/clk_tree_defs.h:31-33`). That looked like a gap
until GPIO0 turned out to be the battery divider: a 32 kHz clock signal and a
divider that demonstrably reads a stable battery voltage cannot share the node. So
the `CONFIG_RTC_CLK_SRC_EXT_OSC` variant of the test is pointless on X4 as well.

**What this evidence is and is not.** It is stronger than a teardown photo for the
question that matters -- a pin doing verified analog duty cannot also carry a working
32 kHz oscillator -- and useless for the question that does not: it says nothing
about whether a part is physically on the board.

Three consequences:

- **X4's parked floor cannot go below the 2.3 mA column** plus whatever the board
  itself draws, **for a firmware that also holds BLE connections.** Light sleep is
  still the large win -- 12 mA to 2.3 mA at the SoC, against 24 mA measured today.
- **A third clock exists and nobody has priced it.** `BT_CTRL_LPCLK_SEL_RTC_SLOW`
  uses the internal 136 kHz RC: no crystal, no pins, and light sleep may power the
  main crystal down. The Kconfig forbids it for the **connection** state -- its
  accuracy is "a lot larger than 500ppm" (`Kconfig.in:418-424`) -- which is why this
  tree dismissed it, correctly, for riding. But the **parked, advertising-only** case
  has no timing contract with anybody, and its current is measured nowhere:
  Espressif's example ships no RTC_SLOW configuration. So "140 uA is unreachable on
  X4" is true of a connection-holding build and **unproven in general**. Cheapest way
  to settle it: one config line on the same bench as the light-sleep smoke test.
  Caveat: the clock is a compile-time choice, so one binary cannot be both. Whether
  it could become a runtime choice is **speculation** -- the controller takes its
  sleep clock from the init-time `esp_bt_controller_config_t`, and this firmware
  already tears the whole BLE stack down and back up per screen, so there may be a
  seam there. Nobody has looked.
- **A future board that wants the crystal has to free both pins**: the buttons off
  GPIO1 (i.e. give up the OEM resistor ladder for digital buttons) **and the battery
  divider off GPIO0**. Stating only the button half -- as this section did until
  review caught it -- ships half a requirement into a board design, where it is free
  at design time and impossible afterwards.
- **On X4 Pro the question is open and separate.** That is an ESP32-S3, where the
  same pins are GPIO15 and GPIO16
  (`components/soc/esp32s3/register/soc/io_mux_reg.h:109-110`), and its profile uses
  `InputStyle::DigitalButtons` rather than the ladder (`BoardConfig.h:1066`) and
  assigns neither pin. So **nothing known** blocks a crystal there -- not "nothing
  structural": that profile is reverse-engineered and incomplete, its `batteryAdc` is
  not isolated yet, and on S3 GPIO15/GPIO16 are `ADC2_CH4`/`ADC2_CH5`
  (`soc/esp32s3/include/soc/adc_channel.h:51,54`), which makes them plausible homes
  for exactly that unlocated battery ADC. Same collision, one board later.
  The prize there is also smaller: the same Espressif table puts **S3 at 230 uA**, not
  140 (`power_save/README.md:136`), before the X4 Pro's 8 MB PSRAM adds its own
  light-sleep draw. Check it when a dev unit arrives -- the boot-log test
  (`CONFIG_RTC_CLK_SRC_EXT_CRYS=y` plus `CONFIG_BT_CTRL_LPCLK_SEL_EXT_32K_XTAL=y`,
  watching for `32.768kHz XTAL not detected`) is the right way, and X4 Pro is now the
  only board worth running it on.

## The low-voltage floor (T-2142)

**Measured on three boards 2026-12-08, one per environment that compiles it**
(`t5s3pro-b`, `x4pro`, `x3`), with `CMD:LOWVOLT SIM` standing in for a draining
cell. On each: Warn after six samples with the popup painted over 5 s later,
Shed (LoRa `ready=1` to `ready=0` and `CMD:LORA ON` refused, T5 S3 Pro only),
Cut to "Battery empty" on the panel, the next power press refused in the boot
log (`boot: cell 3150 mV ... boot refused`), the press after that booting to
Home. **A real cell** crossed every threshold once, on `x4pro`, 2026-12-09 ("A
real cell through the ladder: X4 Pro" below). On a T5 S3 Pro, not yet: the
one try ended above Warn ("A real cell on a T5 S3 Pro: the first try" below).

**Second pass the same day, after the review fixes** (firmware `aa77845c`, same
three boards): an open map menu survives the popup (`t5s3pro-b`, `x4pro`);
external power after a shed brings the group radio back (`t5s3pro-b`, charging
restarted with `CMD:CHARGE OFF` / `ON`: `rung=0`, `LORA ready=1 listening=1`);
`power.csv` off the card holds a `lv_rung=3` row at the cut (241 s) and another
for the refused boot (4 s); leaving File Transfer silent-restarts with no
`LOWV boot` line, so the guard was skipped. The route overview case of the map
repaint was walked 2026-12-09 on `t5s3pro-b` ("A foreign popup needs a full
repaint on the map" below).

Until this, no code reacted to a draining cell. Voltage was read to display
and to log, never to act, and a T5 S3 Pro ran its cell to 2577, 2656 and
2505 mV across two firmware versions with hardware ending each discharge
(parent `docs/BUGS.md`, BUG-040). The ESP32 brownout detector is not that floor:
it watches the chip's rail after the 3V3 regulator, not the cell, and it resets
with no hysteresis.

The decisions are in `src/LowVoltageLadder.h`, platform-free, covered by
`test/low_voltage_ladder`. The I/O is `lowVoltTick()` and `lowVoltBootGuard()` in
`src/main.cpp`.

### The rungs

| rung | trips below | what it does |
|---|---|---|
| Warn | 3450 mV | one popup, "Battery low", painted over after 5 s |
| Shed | 3350 mV | `loraStop()`, and `loraStart()` refuses until external power |
| Cut | 3200 mV | "Battery empty. Charge to use." on the panel, then ship mode on a T5 S3 Pro with no input, deep sleep otherwise |
| boot guard | 3300 mV at boot | the same message, back to sleep, nothing started |

All four are loaded terminal voltage on a running device.

- **3450** is where the SDK's Li-ion table already puts 0 %
  (`freeink-sdk/libs/hardware/BatteryMonitor/src/BatteryMonitor.cpp`, the 3450 mV
  anchor), so the warning and the empty icon agree **where the percent comes
  from that table**. Not on the X4 Pro: its percent is the CW2017 gauge's own
  `SOC` register (`HalPowerManager::getBatteryPercentage()`, the `gaugeAddr`
  branch), and on `x4pro`'s real drain `batt_pct` read **8** at the Warn row
  (3448 mV) and first read 0 at 3383 mV.
- **3200** is 50 mV above the BQ27220's default `SYSDWN` set point (3150 mV,
  SLUUBD4A data memory 0x9240-0x9243) and 100 mV above Meshtastic's default
  cutoff. `SYSDWN` is a status flag on the gauge's interrupt pin and cuts
  nothing. Meshtastic's cutoff is the last point of each board's OCV table, 3100
  mV by default, overridden per variant (`src/Power.cpp`, `src/power.h`,
  commit `48167136`).
- **3300** clears the boot 100 mV above the cut, the BQ27220's own `SYSDWN`
  hysteresis. A cell that tripped the cut under load and rebounded a little at
  rest must not boot into the same load and trip again a minute later.
- **Every rung is 600 mV or more above the 2.5 to 2.6 V** where board A's
  discharges ended. What ends them (a cell protection IC, or the charger's
  depletion threshold) is still `[open]` in BUG-040, and T-2142 was marked
  blocked on it. It does not block these numbers: no candidate for that floor
  sits anywhere near 3.2 V.

**Price of a cut this high:** a cold cell sags several hundred mV under load
(board A, boot 330, sub-zero: 4180 to 3525 mV in one minute), so the cut can
leave capacity unused in winter. That is the safe failure.

### A real cell through the ladder: X4 Pro

**Measured on `x4pro`, 2026-12-09 to 2026-12-10**, firmware
`lowvolt-shipmode-x4pro` (`e53e4248`; its only difference from `develop`
`a302947c` is the `#if FREEINK_DEVICE_LILYGO` block in `setup()`, which the
`x4pro` env does not define). Instrument: the card's `power.csv`, pulled over
File Transfer afterwards. `batt_mv` there is the CW2017 gauge's `VCELL`,
`batt_pct` its `SOC` register, one row a minute plus the forced rows. The
rows are in the parent repo, `docs/power-runs/run11-2026-12-09-x4pro-lowvolt-drain.csv`.

Load: the map up with BLE advertising and no phone (`ble=1`; the map's
`preventAutoSleep()` kept it awake all night), frontlight at 100 % (the boot
log's `FrontlightMgr apply: brightness=100`). Unplugged at about 17:04 from a
full cell, 4286 mV.

| event | uptime | `batt_mv` | `batt_pct` | `lv_rung` |
|---|---|---|---|---|
| unplugged | ~250 s | 4282 to 4259 | 100 | 0 |
| Warn | 36747 s (10 h 12 min) | 3448 | 8 | 1 |
| Shed | 40349 s (11 h 12 min) | 3339 | 0 | 2 |
| Cut, forced row | 41283 s (11 h 28 min) | 3182 | 0 | 3 |
| refused boot, forced row | 3 s | 3274 | 0 | 3 |
| boot on the cable | 3 s | 3529 | 0 | 0 |
| boot on the cell after 32 min of charge | 3 s | 3575 | 18 | 0 |

- **Each rung reached its row one row after the first steady row below its
  threshold**, as six samples a minute apart from it predict: Warn after 3449
  (36687 s), Shed after 3348 (40289 s). Warn to Shed 60 min, Shed to Cut
  15.6 min, Warn to Cut 75.6 min at this load. The cell falls off the knee
  below about 3330 mV: 3339 to 3182 mV in the last 16 min, 3 to 5 mV a minute
  at the start of that span and 13 to 18 at the end.
- **The cut fired 33 to 93 s after the first sample below 3200 mV**: the row at
  41190 s read 3205, the one at 41250 s read 3192, and the forced row came at
  41283 s. Six samples 10 s apart is 60 s, so the count ran as designed.
- **The panel held "Battery empty. Charge to use."** the next morning. The cut
  is deep sleep here: no battery disconnect is known on the X4 Pro ("The cut"
  below).
- **One power press on the cell, about three hours later, was refused.** The
  boot guard's forced row reads 3274 mV: the cell had rebounded 92 mV at rest
  and was still under the 3300 mV clear threshold, which is the case the
  threshold exists for. The panel kept the message. No serial log of that boot
  exists (no cable); the row is the evidence.
- **A USB plug alone does not bring an X4 Pro back from the cut.** The plug
  woke the chip, the boot log ended at `Verifying power button press duration`,
  and the board went back to sleep before the guard ran: no `power.csv` row, no
  repaint. A power press with the cable in then booted to Home with `LOWV boot:
  cell 3529 mV ... external power 1`; the guard never refuses on external power
  (`lowvolt::bootRefused()`). So the rider plugs in and presses, which is how
  the X4 Pro wakes from any sleep. The T5 S3 Pro differs: its cold boot skips
  the hold check, so a plug boots it.
- **After 32 min on the cable** (3529 to 3737 mV and 0 to 18 % while charging,
  charger-raised readings), the board was slept, unplugged and woken on the
  cell: Home at 3575 mV, `rung=0`, then the map on battery for about five minutes and
  File Transfer, `uptime` unbroken at 402 s (`/api/status`). No re-trip, no
  boot loop.

**Not measured here:** the board's draw during the night's deep sleep after
the cut, and the cell's resting voltage at any moment (every reading is under
some load). A full cell with the cable in read `ext=0` at the start: see
"External power is detected imperfectly" below.

### A real cell on a T5 S3 Pro: the first try

**Measured on board A, 2026-12-09 17:01 to 2026-12-10 09:44, and it never
reached Warn.** Firmware `develop` `a302947c`, the build archived in the parent
repo as `docs/firmware-builds/2026-12-09-t5s3pro-lowvolt-real-drain-boarda-a-hung-cpufreq-deadlock-at-3502mv`.
Instrument: a host logger on a USB data link with no VBUS, sending
`CMD:LOWVOLT` and `CMD:BATT GAUGE` once a minute. `mv` is the ladder's own
sample; `volt_mv`, `curr_ma` and `rm_mah` are the BQ27220. Load: the map, GNSS
on, LoRa on, frontlight 100 %, 174 to 211 mA out of the cell.

| time | event | ladder `mv` | `rm_mah` |
|---|---|---|---|
| 12-09 17:01 | start, `rung=0 ext=0` | 4026 | 1477 |
| 12-09 18:57 | a PWR press by a person slept the board | 3889 | 1127 |
| 12-10 08:27 | woken (`reset=8`), same load restored | 3604 | 95 |
| 12-10 09:12 | gauge reads empty: `rm_mah=0 soc_pct=0` | 3498 | 0 |
| 12-10 09:13:54 | loop hung, 19 min silent | 3502 | 0 |
| 12-10 ~09:32 | `POWERON` reset with a charger in, then unplugged | 3501 | 16 |
| 12-10 09:44:35 | last sample on the cell; a charger went in at 09:45 | 3493 | 11 |

`rung=0` on every sample. The lowest was 3493 mV, 43 mV above Warn. Near
3.5 V the cell fell about 1 mV a minute at 200 mA (3541 to 3493 mV,
09:36 to 09:44), so Warn was still tens of minutes away.

What the run did prove:

1. **The gauge says empty while the cell is not.** `rm_mah` hit 0 at
   3498 mV, and the board then ran 30 more minutes on the cell without nearing
   Warn. `fcc` had dropped from 1500 to 1372 mAh during the night's sleep,
   which is the gauge relearning, not the cell losing a tenth of itself
   overnight. This is the case for keying the ladder on millivolts.
2. **The hang was the clock deadlock, not the low cell.** The last lines were
   a group-age redraw and two `Restoring normal CPU frequency` lines one
   millisecond apart, the signature of "Two tasks changing the clock deadlock
   inside the Arduino core" below. `a302947c` predates that fix.
3. **A hung loop disables the ladder.** `lowVoltTick()` runs from `loop()`
   (`src/main.cpp`). A loop that stops takes no samples, so it never cuts, and
   the hung board keeps draining the cell under load. Nothing watches the loop
   in a release build (the same section: neither the task watchdog nor a panic
   sees the deadlock). Below the ladder there is only the hardware floor
   (parent `docs/BUGS.md`, BUG-040).

**The ladder is still unproven on a T5 S3 Pro's real cell.** Next try: a build
with the T-2145 rail cut and the clock fix, both on `develop` now. A board
nobody touches, and the charge current pinned first (parent `docs/TODO.md`,
T-2155): board A charged at 1.86 to 1.91 A, a 1.3C rate, after the hang
(parent `docs/t5s3-power-path.md`, "The factory settings do not survive").

### Why a rung needs a minute, and why it never releases on voltage

A rung trips on **6 consecutive samples 10 s apart** below its threshold. One
sample above restarts the count. Board A's own log has a 648 mV step between two
one-minute rows, and a panel refresh sags the cell for its whole waveform; a dip
must not add up to a rung. Same shape as Meshtastic's counter, which fires on
the eleventh reading in a row 20 s apart (`counter > 10`, about 3.5 minutes),
and the gauge's `SYSDWN` 2 s hold.

A rung **only climbs while on battery**. Shedding load raises the terminal
voltage, and so does a cell warming in a pocket; neither puts charge back.
Releasing on that would warn, shed, re-enable and warn again. Only external
power releases the ladder, and with an input present it does not count samples
at all: the T5 S3 Pro's gauge then reads the BQ25896's regulated node near 4.2 V,
not the cell (parent `docs/TODO.md`, T-583).

A failed read (0, or outside 2000..5000 mV) neither counts nor resets. Resetting
would let a flaky bus hold the cut off forever; counting would let it trip one.

### What is shed, and what is deliberately not

Only LoRa. BLE is the position source on a phone-fed board and the GNSS receiver
is on a T5 S3 Pro: dropping either turns the device into a map with no dot, the
one thing it exists to show. Wi-Fi only runs inside a screen the rider opened on
purpose, and the cut tears it down. The frontlight is the next candidate (tens
of mA, "The frontlight is tens of milliamps, not 8" above) and is not shed: at
night it is what makes the map readable at all. When external power releases
the ladder, the screen that is up asks for the radio again
(`Activity::onLowVoltageReleased()`, the map and the group screen): the shed's
`meshStop()` cleared every hold, and those screens ask only in `onEnter()`.

### How the references do it

Read 2026-12-08, each at the commit named. Same five questions for each.

| project | commit | sustain | shed first | boot guard | cut |
|---|---|---|---|---|---|
| Meshtastic | `48167136` | `counter > 10` readings 20 s apart, below the last point of the board's OCV table (3100 mV default) | nothing | none: a flat node boots, runs ~3.5 min, sleeps again | deep sleep; `PPM->shutdown()` (`BATFET_DIS`) on BQ25896 boards for a sleep-forever, its `t5s3_epaper` variant included (`src/sleep.cpp`); 2.6 V PMU killswitch on AXP boards only |
| CrossPoint upstream | `0528c2f7` | none | skips the sleep-time Wi-Fi join below 20 % (`src/main.cpp`) | none | none |
| OpenTrailPaper | `1a1a2a13` | none | none | none | none: a flat cell is a `reset("brownout")` (`sim/README.md`) |
| LilyGo factory firmware | `87436b5c` | none | none | none | `PPM.shutdown()` from the UI only (`examples/factory/main/ui_port.cpp`) |
| T5-Offline-GPS | `2684d548` | none | none | none | manual deep sleep |

**Same shape:** Meshtastic's consecutive-reading counter, reset by one good
reading or by USB, is ours. **Nobody did:** a graded ladder, a boot guard, a
rung held until external power, anything for cold sag, or a check for an
input before `BATFET_DIS`. **Same write now:** the cut on
the T5 S3 Pro, where both Meshtastic and the vendor use `BATFET_DIS`. **Not a cut, do not copy:** the vendor's
`setSysPowerDownVoltage(3300)` writes `SYS_MIN`, the rail the charger holds
while it has an input (SLUSC76C 9.2.6.1). Ideas only; Meshtastic is GPL.

### The cut: ship mode on the T5 S3 Pro, deep sleep everywhere else

Both go through `enterDeepSleep(false, message, /*batteryCut=*/true)` -- the
normal sleep path, the sleep screen replaced by the message, quick resume off
for that one sleep. The boot guard's refusal takes the same path.

**Deep sleep is not off.** On the X4 it is a real battery disconnect already
(the GPIO13 latch in `HalPowerManager::startDeepSleep()`). On the X3, X4 Pro
and T5 S3 Pro the board keeps drawing its unmeasured floor ("The board's own
floor is unpriced" below), and on board A that drain ran on until the charger's
own depletion cut, after which only USB brought the board back (parent
`docs/BUGS.md`, BUG-040).

**Walked on `t5s3pro-b` 2026-12-08** (firmware `6244d755`, `CMD:LOWVOLT SIM
3150`): with the cable in, the cut and the refused boot both deep-slept with
`cut: deep sleep, not ship mode (reads_ok=1 reg0b=0x5E reg11=0x99)` -- adapter,
charge terminated, `PG_STAT` 1, `VBUS_GD` 1, while the ladder read `ext=0`, so
the charger's own bits caught the terminated charge `isUsbConnected()` misses --
and `batfet_dis=0` after. With the cable pulled before the sixth sample, "Battery
empty" stayed on the panel; a USB plug brought the board to Home with `Cold boot
from the charger ...`, and in a separate run a 2 s PWR hold brought it to Home
with `reset=1 sim=0 batfet_dis=0` read afterwards: a power-on reset, so the rail
had gone to zero, and the bit cleared itself on exit. The gauge kept its
capacity through it (`Design capacity load settled in 3 ms: dc=1500 fcc=1500`):
it sits on the cell side of the FET.

**A 2 s PWR hold wakes it every time; a short tap does not.** On 2026-12-08 one
2 s hold of five came back to "Battery empty" and the USB plug after it reached
Home, with no log. Re-walked 2026-12-09 on `t5s3pro-b` (firmware `6244d755`,
code-identical to `develop` `a302947c`), cell 4.1 V:

- **2 s hold after a battery-only cut: 9 of 9 reached Home**, each read back
  `reset=1 sim=0 batfet_dis=0` with a fresh uptime. With the 4 of 5 from
  2026-12-08 that is 13 of 14 on this build.
- **A tap of about 0.3 s after a battery-only cut: "Battery empty" stayed.** A
  USB plug right after it reached Home with no button. That is the 2026-12-08
  pattern exactly: the panel holds the message because nothing woke, and the
  plug exits ship mode on its own. `QON` has to stay low for `tSHIPMODE`
  before the charger closes the FET: 0.9-1.3 s per SLUSC76C p.12, as the
  parent repo's `docs/device-test-protocol.md` cites it (the datasheet is not
  on this machine and was not re-read for this pass).
- **A cut with the cable still in deep-sleeps, and PWR cannot wake that.**
  One run the cable was still in at the sixth sample: `rung 0 -> 3`, then the
  port went, with no `cut:` line in the capture. A 2 s PWR hold changed
  nothing (PWR is the charger's button, not a wake source of the chip), and
  neither did pulling the cable and plugging it back; the deep-sleep wake is
  ext1 on the firmware button only (`freeink-sdk`
  `libs/hardware/PowerManager/src/PowerManager.cpp`, `esp_sleep_enable_ext1_wakeup`).
  BOOT woke it: a short press left "Battery empty", a 1 s hold reached Home.
  This case cannot explain the 2026-12-08 run, because there the USB plug did
  wake the board.

So the odd run was most likely a PWR press shorter than `tSHIPMODE` -- read off
the reproduction, not proven for that run, which left no record. A rider who
taps PWR gets no response and has to hold it; the panel says nothing about
which button or how long. `x4pro` and `x3` walked the same day (firmware `e53e4248`): cut, refused
boot, boot to Home, and no `cut:` line, because there the ship-mode function
returns before reading anything.

**On the T5 S3 Pro the cut opens the battery FET**, `lowVoltShipModeCut()` in
`src/main.cpp`: the BQ25896's `REG09` bit 5 `BATFET_DIS`, ship mode. SYS falls
to zero and the cell feeds only the charger's and the gauge's quiescent draw.
It runs last, after `display.deepSleep()`, so the panel holds "Battery empty"
with no power and nothing is mid-transaction when the rail goes. Two ways back,
both a power-on reset:

- **The PWR button.** `S4` sits on the charger's `QON` pin (parent
  `docs/devices/lilygo-t5-s3-pro.md`), and `QON` held low for `tSHIPMODE`,
  0.9-1.3 s, exits ship mode (SLUSC76C 9.2.10.2, p.12). Nothing on the ESP32
  side can wake it: it has no supply.
- **Plugging in.** "Plug in adapter" is the first exit event on the same list.

**Both wakes are cold boots, and a cold boot is not verified as a power-button
hold on this board** (`setup()`, the `WakeupReason::PowerButton` case). With no
USB-detect line, `HalGPIO::getWakeupReason()` calls any `POWERON` reset a
power-button wake, and the hold check then waits for the firmware's power
button, BOOT (GPIO0). The rider is pressing S4, which no MCU pin can see, or
plugging in, so the first build sent every ship-mode wake straight back to deep
sleep with no repaint: on `t5s3pro-b` a 3 s S4 hold and a USB plug both left
"Battery empty" on the panel, and the plug's log ended at `Verifying power button
press duration`. Holding BOOT through it is no answer either: GPIO0 low at a
power-on reset is the ROM's download mode. On this board a `POWERON` reset only
ever comes from the charger switching the rail on, so it boots without the
check. A USB plug into a board in ship mode therefore boots it to Home, not
only to charging.

**Ship mode only when the charger itself reports no input**,
`lowvolt::cutAction()` in `src/LowVoltageLadder.h`, host-tested. Three bits
must all read zero: `REG0B` `VBUS_STAT` (bits 7:5) and `PG_STAT` (bit 2),
SLUSC76C Table 17, and `REG11` `VBUS_GD` (bit 7), Table 23. No one of them is
enough: `VBUS_GD` is set first, at poor-source qualification (9.2.3.2);
`PG_STAT` only after input type detection (9.2.3.3); and `VBUS_STAT` keeps its
previous value when `AUTO_DPDM_EN` is off (9.2.3.3). Never
`gpio.isUsbConnected()`, which reads "charging" and misses a terminated or
JEITA-suspended charge with USB plugged in. Any input, a failed read, or another
board means deep sleep, which is the old behaviour and strands nothing. The
reason it matters: `BATFET_DIS` is honoured with VBUS present (parent
`docs/t5s3-power-path.md`, measured 2026-09-12), so with an input the board
would keep running off USB with its cell disconnected and not charging.

The write sets `BATFET_DIS` and clears `BATFET_DLY` (bit 3, reset value 0) in
one read-modify-write; a delayed turn-off (`tSM_DLY`, 10-15 s) would outlast the
check that follows. **Still running two seconds after the write** means the cut
did not happen -- a failed write, or an input that arrived between the check and
the write. The bit is then cleared again and the board deep-sleeps, with a
`LOWV` error line.

Prior art does the same write: LilyGo's factory firmware powers off with
`PPM.shutdown()` (`examples/factory/main/ui_port.cpp`, `ui_shutdown()`), which is
`REG09 |= 0x20` and nothing else; Meshtastic calls `PPM->shutdown()` in
`doDeepSleep()` under `HAS_PPM`, set by `variants/esp32s3/t5s3_epaper/variant.h`,
and only for "sleep forever", because a timed wake needs the RTC (commit
`48167136`). LilyGo's library says the board "cannot be turned off when USB is
connected" (`PowersBQ25896.tpp:897-899`). True of the board, not of the bit: the
2026-09-12 bench read `BATFET_DIS` back as 1 with VBUS present, and the board
kept running off USB. That is the case the input check exists for.

**Not used:** the SGM41562's ship mode (`BatteryMonitor::enterShipMode()`,
Picco only today). The X3 has no known battery cut: upstream left it out of the
GPIO13 latch (`HalPowerManager::startDeepSleep()`, upstream `9b388513`), and
whether its board has one is unread.

### External power is detected imperfectly, and the gap is accepted

`gpio.isUsbConnected()` falls back to "charging" on boards with no USB-detect
line (X4 Pro, T5 S3 Pro). An input present while the charger declines to charge
-- a cold cell under JEITA does exactly that -- reads as no input, so the ladder
may cut a device USB is running. A nuisance on a flat cell; the opposite mistake
runs a cell into the floor.

The same fallback means **a charger that has terminated reads as no input**, so
a rung reached on a full cell (only possible with `CMD:LOWVOLT SIM`) is not
released by the cable that is plugged in: `t5s3pro-b` stayed at `rung=2` with
`ext=0` at 4113 mV after `SIM 0`, 2026-12-08. On a real draining cell this
cannot happen, because a charger in front of a cell below 3.45 V is charging.
On a bench, `CMD:CHARGE OFF` then `ON` restarts charging on a T5 S3 Pro and
releases the rung within one sample (measured on `t5s3pro-b`); elsewhere, reset
the board after a SIM walk.

The X4 Pro reads the same way: on 2026-12-09 `x4pro` answered `CMD:LOWVOLT`
with `ext=1` at 4293 mV and, two minutes later with the cable still in,
`ext=0` at 4286 mV, once its charger had terminated. So the ladder counts
samples on a full X4 Pro sitting on its cable. Harmless at 4.2 V.

### A foreign popup needs a full repaint on the map

The first board pass left "Battery low" on the T5 S3 Pro's map for good:
`requestUpdate()` repainted the header around it and nothing else, because the
map's render only redraws what changed. The console's `redraw` verb, which is
`renderCurrent()`, cleared it. So `Activity::repaintAfterOverlay()` exists:
`requestUpdate()` by default, a full repaint on the map. Confirmed on
`t5s3pro-b` and `x4pro` after the fix. Anything else that draws over the
framebuffer from outside an activity should call it too.

The map's version is not `renderCurrent()` alone, which the review found the
same day: that request clears `overviewShown_`, so a route overview came back
as the street map, and it painted over an open map menu that then stayed live
and invisible. It repaints the overview when the overview is up, and paints an
open menu back after the frame (`paintPopup()`). The menu case is walked on
`t5s3pro-b` and `x4pro`. The overview case is walked on `t5s3pro-b`,
2026-12-09 (firmware `6244d755`, code-identical to `develop` `a302947c`):
`CMD:GOTO_MAP /explorink/trips/baba-serp.tir` drew the overview, `SIM 3300`
reached `rung=2` after 59 s, the screenshot at 60.5 s held "Battery low" over
the route, and the one at 67.8 s held the route overview again with no popup
-- trip name, the route, no rider marker -- and the panel matched it by eye.
`x4pro` has the same code path and was not walked for this case.

### Seeing it

- `power.csv` gains `lv_rung` as its last column (0 ok, 1 warned, 2 shed, 3
  cut or boot refused). The cut and the refusal each force one row right before
  sleeping (`PowerLog::tick(true)`); the normal one-a-minute row would never come.
  So a card read after a dead ride says whether the floor fired or the hardware
  ended the ride. Read back off `t5s3pro-b`'s card, 2026-12-08. The row carries
  the real `batt_mv` even during a `SIM` walk: the log reads the cell, not the
  ladder's input.
- Log tag `LOWV`: the boot reading, every rung change, a deferred cut.
- `CMD:LOWVOLT` (devel envs only, `ENABLE_LOWVOLT_CMD`) reports the ladder;
  `CMD:LOWVOLT SIM <mv>` feeds it a fake cell with external power forced absent,
  because the host sending it is on USB. The value is `RTC_DATA_ATTR`, so it
  survives the cut's deep sleep, and the boot guard consumes it: a simulated
  empty cell refuses exactly one boot, and the next press boots normally. A board
  that could not be woken would have to be opened, and none is. **A ship-mode
  cut loses it**: the wake is a power-on reset and RTC memory goes with the
  rail, so on a T5 S3 Pro on battery the boot after the cut reads the real cell.
  `reset=` in the report is `esp_reset_reason()` as a number (`esp_system.h`:
  1 `POWERON`, 8 `DEEPSLEEP`), which tells the two cuts apart afterwards.

A gauge data-memory write in flight (`gaugeload::busy()`) defers the cut by one
sample, as it already defers the sleep timer.

### The boot guard reads five times and skips silent reboots

One read at boot is what this ladder argues against everywhere else, and it is
taken right after the splash refresh and SD mount. So the guard takes five reads
200 ms apart and refuses on the **highest**, the one least depressed by load. A
silent reboot (`silentRestart()`, leaving a Wi-Fi screen) skips it: the device
was running a moment ago under the running ladder, and one loaded read there
turned a usable Shed-rung cell into "Battery empty" in review. A refused boot
leaves the resume state alone, so a charged device still reopens the book.

A cached "charging" can outlive a failed charger read
(`HalPowerManager::isCharging()` keeps the last good value), and it would hold
the ladder at Ok. Accepted: the X4 Pro reads charging off its `STAT` pin, which
is always known, and on the T5 S3 Pro the charger and the gauge share one I2C
bus (`BoardConfig.h`, one `i2cSda`/`i2cScl` per `batteryGauge`), so a bus that
fails the charger read fails the voltage read too, and an implausible voltage
counts for nothing. Read off the code, not provoked on a board.

## Deep sleep must cut the GNSS/LoRa rail (T5 S3 Pro, T-2145)

**The measurement.** Board A, firmware `develop` `a302947c`, instrument the
BQ27220 gauge over `CMD:BATT GAUGE`. Put to sleep from the map with GNSS on,
by a PWR press, 2026-12-09 18:57: 3889 mV under 181 mA load, `rm_mah` 1127,
soc 76 %. Woken 2026-12-10 08:27 with `reset=8` (a deep-sleep wake): 3604 mV,
`rm_mah` 95, soc 7 %. **About 1030 mAh in 13.5 h, about 76 mA average
asleep.** The gauge relearned `fcc` from 1500 to 1372 mAh in the same night, so
if it scaled `rm` with `fcc`, about 96 mAh of the drop is the recount, not
charge spent (1127 x 128 / 1500): read it as 69 to 76 mA. The vendor's whole-board deep sleep is about 0.87 mA (read off a
vendor photograph, parent `docs/power-test-runbook.md`). The frontlight was
dark all night (maintainer, 2026-12-10).

**The mechanism, read off the code.** Three facts in `src/main.cpp` add up:

1. `MapActivity::onExit()` calls `gnss.end()`, which calls
   `gnssPowerEnable(false)`. Since the rail linger (`d4d32f32`, 2026-12-04)
   that hands the rail to `kRailUserGnssLinger` instead of releasing it, so
   the user mask stays non-zero and `t5s3RailHold()` leaves the expander pin
   up.
2. `enterDeepSleep()` runs the activity's exit (through `goToSleep()`), then
   `loraStop()` and the `LORA_RST` hold. Nothing in it touched the rail.
   `loraStop()` releases only `kRailUserLora`.
3. The linger expires in `gnssRailLingerTick()`, in the main loop, which deep
   sleep stops. The rail enable is PCA9535 pin `IO00`
   (`PCA9535_IO00_LORA_GPS_EN`), and the expander keeps its output register
   through deep sleep (the comment in `enterDeepSleep()`; `docs/gnss.md`,
   "Also found, and it matters for testing", saw it survive a reflash).

So every sleep taken from the map with the receiver on, since `d4d32f32`, kept
the L76K and the SX1262 powered all night. Before `d4d32f32` the map exit
dropped the rail. A `CMD:GNSS ON` session from the host held the rail through
sleep before and after, since nothing ever released `kRailUserGnss` there.

**Every sleep path goes through the one function.** PWR press, the auto-sleep
timeout (`enterDeepSleep(true)`), the low-voltage cut and the boot guard's
refusal (`batteryCut=true`) all call `enterDeepSleep()`. The cut's ship mode
(`lowVoltShipModeCut()`) opens the battery FET and ends every drain, the rail
included, but only when the charger sees no input; with input present it falls
back to the same deep sleep. Read off the code.

**The fix**, `t5s3RailCutForSleep()`, called from `enterDeepSleep()` after the
`LORA_RST` hold: the vendor's own order (LilyGo factory
`examples/factory/main/ui_port.cpp`: sleep the radio, drive NRESET low, hold
the pad, then cut the rail). It ends a running `CMD:GNSS ON` session first so
the UART closes before the receiver loses power, then writes the expander pin
low **whatever the mask says**, and zeroes the mask. Forced on purpose:
`t5s3RailHold()` skips the expander when the mask already reads empty, and the
mask is RAM, so after a soft reset (panic, `ESP.restart()`) it reads empty
while the expander still holds the rail up. The `LORA_RST` hold stays: it is
what keeps the radio off the card's bus if the rail write ever fails. The log
says `sleep: GNSS/LoRa rail cut (users were 0x.., write ok)`. Do not count on
seeing it over USB: the port drops as the chip sleeps, and on 2026-12-10 the
last lines (this one, `Entering deep sleep`) reached the host in one sleep of
three on board A. The proof that the cut ran is `CMD:SDBUS` after the wake,
below.

**The fix, measured on hardware, 2026-12-10.** Board A, instrument the FNB58
USB meter (`tools/usbmeter_read.py` in the parent repo) on VBUS, with
`CMD:CHARGE OFF` first. Charging off opens the BATFET, so VBUS carries the
whole board and the cell is out of the path (`docs/charge-control.md`). Each
leg: map with GNSS on, sleep by the button the firmware logs as `Power (6)`,
cable in, then the mean of 100 to 140 s of deep sleep, starting 20 s after the
USB port dropped.

| leg | firmware | rail asleep | VBUS asleep | `rail=` after wake |
|---|---|---|---|---|
| A | `a302947c`, linger 300 s (default) | held | **66.0 mA** (64.5..75.3) | 1 |
| control | `a302947c`, `CMD:GNSS LINGER 0` | cut by the linger path | **34.3 mA** (34.2..34.5) | -- |
| fix | `gnss-rail-sleep-cut` `4137bed1`, linger 300 s | cut by `t5s3RailCutForSleep()` | **34.3 mA** (34.2..34.4) | 0 |

So the fix does what the control does on the old build: it saves about
**32 mA at VBUS asleep**, half the sleep draw. Awake on the map the same board
drew about 106 mA at VBUS. The overnight cell drain (76 mA) and leg A (66 mA at
5.04 V, about 330 mW) are the same size, so this VBUS number tracks the cell
drain closely enough for an A/B. It is not the cell current: the charger's own
conversion sits in it.

**The rail's sleep cost is bigger than its awake cost. `[open]`** 32 mA asleep
against about 7 mA awake with the receiver tracking (`docs/gnss.md`, "What the
window costs", board B, also at VBUS). In sleep the SX1262 is in reset
(`LORA_RST` held low) and the L76K has no UART partner. Either could draw more
there than awake; not separated.

**The gauge cannot run this A/B.** A 40 min gauge leg on `a302947c`, same
state, cable out, read `rm_mah` 1196 to 1181. That gives 17 to 26 mA depending
on when the cable came out, against 66 mA on the meter for the same state.
The BQ27220's 5 mA deadband (parent `docs/usb-power-meter.md`, "The gauge's
floor is a lie") also means a leg near the vendor's 1 mA would read no change
at all. Use the gauge only for overnight-scale drains, like the 76 mA that
found this.

**What the rail does not explain: 34 mA at VBUS stays in deep sleep, on both
builds. `[open]`** It is about 40 times the vendor's 0.87 mA. The 2026-12-04
estimate of the rail's cost (7 mA) had made the rail look like a tenth of the
problem. The meter shows it was half, and the other half is still there.
Candidates, none checked: the panel PMIC (TPS65185, driven through the same
expander, `PCA9535_IO13_TPS_PWRUP` and `PCA9535_IO15_TPS_WAKEUP`) left awake by
`display.deepSleep()`; another expander output left driving a load; the
charger's own draw with the BATFET open and VBUS present, which a VBUS meter
cannot separate from the board. The board did not boot during any leg: the
USB port stayed gone, and the two rail-down traces stayed inside 34.2 to
34.5 mA. What
settles it: the same sleep with each candidate forced off, one at a time, on
the meter.

**What the other T5 S3 Pro firmwares do before deep sleep, read 2026-12-10
(T-2146).** Three projects on this board, read at their default branch heads
of that day. Read off the code, not measured by us.

| step | LilyGo factory `ui_sleep()` | OpenTrailPaper `shutdownDevice()` | T5-Offline-GPS `powerOff()` | ours `enterDeepSleep()` |
|---|---|---|---|---|
| GT911 sleep command (`0x05` to `0x8040`, INT driven low) | yes | yes | yes | **no** |
| `TOUCH_RST` (GPIO9) low and held | yes | yes | no | **no** |
| `LORA_RST` low and held | yes | yes | no | yes |
| GNSS/LoRa rail (expander `IO00`) off | yes | yes, then logs the readback | yes | yes (T-2145) |
| Pins facing the dead rail driven low or pulled down | no | yes: GPS TX, LoRa CS/RST, MOSI, SCLK low; GPS RX, LoRa IRQ/BUSY, MISO pull-down | no | no |
| Panel PMIC down | `epd_poweroff()` | waits for it, then reads the TPS65185 and the expander back and forces it down | `einkPower(0)` | `display.deepSleep()`, the `powerOff` hook drops `TPS_WAKEUP` |
| Panel bus pins parked low | no | yes (CKV/SPV were left high) | no | no |
| Frontlight `BL_EN` (GPIO11) low and **held** | `analogWrite(0)` only | yes | yes | `setBrightness(0)` only |
| SD CS high and held | no | yes | no | no |
| All wake sources cleared, then ext0 on BOOT (GPIO0) | ext0 only | yes, and the pull-up set through `rtc_gpio` | ext0 only | SDK `deepSleepUntilPowerButton()` |

Sources: `Xinyuan-LilyGO/T5S3-4.7-e-paper-PRO` branch `H752-01`,
`examples/factory/main/ui_port.cpp` `ui_sleep()`, with
`lib/SensorLib/src/TouchDrvGT911.hpp` `sleep()`; `RaemondBW/OpenTrailPaper`
`src/ui_dashboard.cpp` `shutdownDevice()` and `src/epd_compat.cpp`
`epdc_park_pins()`, `epdc_power_off_verify()`; `jcyrio/T5-Offline-GPS`
`EpaperMovingMap/EpaperMovingMap.ino` `powerOff()`. Ours: `src/main.cpp`
`enterDeepSleep()`, `lib/hal/HalPowerManager.cpp` `startDeepSleep()`, SDK
`libs/hardware/BoardT5S3/src/LilyGoT5S3LgfxConfig.cpp` (the power hooks),
`libs/hardware/FrontlightManager/src/FrontlightManager.cpp` (`off()` is
`setBrightness(0)`).

**What that says about the 34 mA.**

1. **The GT911 is the one thing every other firmware does and we do not.**
   All three put it to sleep, two also hold its reset. Ours leaves it scanning
   through deep sleep. Its current in that state is `[open]`: the Goodix
   datasheet figure is not read yet, and the meter answers it faster.
2. **OpenTrailPaper hit the same size of drain twice on this board.** Its
   comments name about 30 mA "off" with the panel PMIC's rails not verifiably
   down, and a steady about 32 mA with the panel verified off, which it then
   blamed on the GPS/LoRa rail. Its best measured deep sleep is about 2.5 mA,
   on the cell by coulomb count, on an epdiy build
   (`investigations/battery-life.md`). That is a floor someone has reached on
   this hardware; the vendor's 0.87 mA is the other one.
3. **The panel bus is probably not our problem, but nobody checked.**
   OpenTrailPaper's parked pins matter because, its comment says, its
   `gpio_deep_sleep_hold_en()` froze every pad as it was, CKV and SPV high.
   On our pinned ESP-IDF (5.5.2) that call holds only the pads that also had
   their own `gpio_hold_en()` (`components/esp_driver_gpio/include/driver/gpio.h`,
   the note on `gpio_deep_sleep_hold_en()`), which for us is `LORA_RST` alone,
   so our panel pins are not held high. Whether our `powerOff` hook actually ran before sleep is not
   read back; OpenTrailPaper found its blind wait was not enough.
4. **Cheap to copy whatever the answer:** the frontlight pin held low and the
   SD CS held high. Two of three do the first, one the second.

So the order for T-2146: the GT911 sleep plus `TOUCH_RST` held low first, on
the meter, the same legs as T-2145 (done: 4.2 mA, below). Then a readback of
the PMIC and the expander's port 1 before sleep. Then the frontlight and SD
holds.

**The GT911, measured 2026-12-10 evening (T-2146).** Board A, same
instrument and legs as T-2145 above, both legs within ten minutes:

| leg | firmware | VBUS asleep (60 s on) |
|---|---|---|
| baseline | `develop` `b5597523` (rail cut, GT911 left running) | **34.32 mA** (34.21..34.46) |
| GT911 parked | `t2146-sleep-floor-prior-art` `d3cd73ab` | **30.13 mA** (30.05..30.20) |

So parking the GT911 (`t5s3TouchSleepForSleep()`: sleep command, then
`TOUCH_RST` held low) saves **about 4.2 mA at VBUS**. Real, and well short of
the 34 mA. The log read `sleep: GT911 parked (addr 0x5D, sleep cmd ok, RST9
held low)`. Touch came back after the wake: three taps logged within 5 s of
Home, so the boot-side `gpio_hold_dis()` before `gpio.begin()` works. **About
30 mA at VBUS stays `[open]`.** The baseline matched the afternoon's 34.29 mA,
so the instrument and the board did not drift between the runs.

**The same sleep on the cell: single-digit mA, not 30. Measured 2026-12-10
night (T-2146).** Board A, `d3cd73ab` (code-identical to `develop`
`878b1e2a`). VBUS switched off at the cable for the whole leg: the meter read
at most 0.029 V for the hour, and the charger said `vbus_stat=0 pg=0`. Same
state as the meter legs: map, GNSS on, then BOOT held. The log read the rail
cut (`users were 0x04, write ok`) and `GT911 parked (... sleep cmd ok ...)`.
Instrument: the BQ27220's `rm_mah`, on the cell.

| point | time | `rm_mah` | awake draw |
|---|---|---|---|
| last read before sleep | 20:55:35 | 1227 | about 93 mA, 41 s to sleep |
| deep sleep | 20:56:16 to 21:56:37 (60.3 min) | | |
| first read after wake | 21:57:48 | 1220 | about 85 to 93 mA, 72 s, two boots |

The drop is 7 mAh, plus or minus 1 at each end. About 2.8 mAh of it is the
113 s awake. That leaves **about 4 mAh in the hour asleep: about 4 mA, range 2
to 6 mA.** One caveat bounds it from below: the gauge is sealed and its
`Deadband` is unread, probably TI's 5 mA (parent `docs/t5s3-power-path.md`,
"Deadband, 5 mA"). If it is 5 mA and the sleep current sits under it, the gauge
integrated nothing asleep and the 4 mAh is quantization. Then the number is
"under 5 mA" with no lower bound. Either way the reading is the same: **the
cell sees single-digit mA in deep sleep.** The 30.1 mA at VBUS for the same
build and state is not the board.

What that means:

1. **The VBUS meter is an A/B instrument here, not the rider's number.** Its
   deltas (T-2145's 32 mA, the GT911's 4.2 mA) are real changes of state. Its
   absolute holds about 25 mA that the cell does not pay. That 25 mA sits on
   the VBUS path: the charger's converter at light load with `CHARGE OFF`, and
   whatever else hangs on VBUS. What it is: `[open]`, and it does not reach a
   rider on battery. It is not a constant offset either. Before T-2145 the
   cell paid about 76 mA overnight against 66 mA at VBUS. After both fixes it
   pays about 4 against 30. So the cell's own saving was about 70 mA, against
   36 mA seen at VBUS. Why the two instruments disagree in different
   directions: `[open]`.
2. **On battery, 1,372 mAh (the gauge's `fcc`) at 4 mA is about 14 days
   asleep, and at 5 mA about 11.** OpenTrailPaper's 2.5 mA and the vendor's
   0.87 mA are still below us, but the gap is a few mA, not 30.
3. **The gauge cannot close that gap as configured.** A longer leg narrows the
   quantization, but not the deadband. LilyGo's factory image writes
   `Deadband` 1 mA (parent `docs/t5s3-power-path.md`). Writing the same at
   boot is the cheapest instrument for the last few mA, and it needs the
   gauge unsealed first.

**Two side findings from the same run.** After every wake from deep sleep,
`CMD:` went unanswered on Home. Once (fix build) the firmware said why:
`serial head byte 0x5B ([), 16 pending, unconsumed for 5 s -- draining it`,
and it still did not answer after the drain. A DTR/RTS pulse brought it back
both times (parent `docs/synchro.md`, "One stray byte wedges `CMD:`"). It
happened again after the evening's GT911 wake (`0x5B`, 17 pending). `0x5B` is
`[`, the first byte of every line this firmware logs, so the bytes look like
the board's own output coming back. Hypothesis, not tested: the host tty echoes
the boot log back in the moment between the capture opening the port and
setting raw mode. And
`CMD:CHARGE ON` leaves the charger watchdog at `wd_s=0`, by design (see the
`CHARGE` handler).

## The board's own floor is unpriced, and it bounds every sleep state

**Read off the code 2026-08-19. Open on hardware.**

`PowerManager::powerDownRailsForSleep()` drives every switched peripheral rail to
its off level and latches it through deep sleep -- **and it is a no-op on X4 and
X3**, whose profiles have no rail-enable pins
(`freeink-sdk/libs/hardware/PowerManager/src/PowerManager.cpp:73-82`, and the
comment at its call site in `lib/hal/HalPowerManager.cpp`).

So in any state that keeps the battery latch closed, the SD card, the battery
divider, the regulator's quiescent current and the panel controller stay powered.
Today's "off" measures near zero only because cutting the latch
(`lib/hal/HalPowerManager.cpp:100-109`) removes the whole board from the battery.

**Consequence for every number in this file.** If that floor is 1 mA or more, the
SoC's 5 uA deep sleep is irrelevant, and on X4 it is the only term left to argue
about at all now that the crystal is ruled out.
It has never been measured and **on X4 and X3 it never will be**: measuring it needs
a uA meter in series with the battery, and no device is ever opened (parent
`CLAUDE.md`, "Never open a device. Ever. Add to it instead.", 2026-08-22). The
`power.csv` instrument cannot see microamps and a USB meter charges the cell.

**The "never" is about devices, not about this project.** The parent rule's scope was
clarified 2026-08-26: it covers a finished product with a case and a cell inside it,
not a bare development board whose cell arrives on a connector. So this same floor
**is** measurable on the LilyGo T5 E-Paper S3 Pro, whose cell lands on connector `P2`
and which already carries a 10 mOhm shunt into a BQ27220 -- see
`power-test-runbook.md`, "But the rule stops at a finished product". That number will
not transfer to an X4: different silicon, different rails, a different PMIC. What it
gives is the first floor this project can measure at all, and a method that works the
next time hardware arrives on a connector.

So the floor is not an open question with a plan behind it, it is a **permanent
upper bound**: whatever it is, it is below the cheapest state a run has reached,
which is run 5's **1.76 %/h** in Observe with the radio off. Every sleep-state
number in this file inherits that bound rather than a value, and experiment 1 in
[`power-idle-sleep.md`](power-idle-sleep.md) is retired rather than pending.

## Wake sources on this chip: deep sleep is the button, light sleep is anything

**Primary source, ESP-IDF 5.5.2.260206 on disk, read 2026-08-19.**

- **Deep-sleep GPIO wake is GPIO0-5 only** on C3
  (`SOC_GPIO_DEEP_SLEEP_WAKE_VALID_GPIO_MASK`,
  `components/soc/esp32c3/include/soc/soc_caps.h:177`). The power button is
  GPIO3 (`BoardConfig.h:694`) and qualifies. The other buttons are on an ADC
  ladder (`BoardConfig.h:687`), polled rather than wired to a wake line, so they
  cannot wake anything.
- **There is no wake-on-BLE from deep sleep.** The chip does have a BT wake
  source -- `SOC_PM_SUPPORT_BT_WAKEUP` is 1 (`soc_caps.h:446`) -- but it is a
  **light sleep** source. Deep sleep powers the radio down and the link is gone.
- **There is no ULP.** `soc_caps.h` defines no `SOC_ULP*` for C3 at all, so
  nothing can watch a sensor while the CPU sleeps. Combined with the X4 having no
  IMU (`BoardConfig.h:707`), the device cannot detect its own motion in any
  power state.

## `sdkconfig.defaults` is generated and gitignored -- cite `platformio.ini`

The `sdkconfig.defaults:NNNN` citations in this file and in `power-plan.md` point
at a file that is **not in the repository**: it is generated from
`platformio.ini`'s `custom_sdkconfig` block and ignored (`.gitignore:34-35`). A
fresh clone or a new worktree does not have it, and its line numbers move every
time it is regenerated.

What we actually set lives in `platformio.ini` (`custom_sdkconfig`, the BLE and
modem-sleep block around `:120-160`). Cite that. Treat a
`sdkconfig.defaults` line number as a note about the generated snapshot on one
machine, not as a reference anyone else can follow.

## The state-3 baseline: ~45 mA over 11.5 hours

**Measured on hardware, 2026-08-15.** The first run long enough to be worth
quoting. Map screen up and BLE linked the whole time, hike mode, rung 0, mostly
stationary: 100 % at 10:30, 21 % at 22:00.

`power.csv` was pulled off the device the same evening, so these are
millivolt-derived, not percent-derived:

| | 99 % -> 21 % | full discharge |
|---|---|---|
| Duration | **11.42 h** | 12.94 h (to 5 %) |
| Voltage | 4220 -> 3547 mV | 4220 -> 3380 mV |
| Slope | **58.9 mV/h** | 64.9 mV/h |
| Implied draw at 650 mAh | **44.4 mA** | 47.2 mA |
| Extrapolated full cycle | **14.6 h** | 13.8 h |

This is the working baseline for the plan's state 3 ("map screen, phone
connected"). It agrees with ride 1 above (~46 mA) by a route with completely
different contamination, which is why it is trusted where either ride alone was
not.

### What the counters say the money went on

Deltas across the 11.42 h window. This is the part that was previously inferred
from the code and is now measured:

| Counter | Over the run | Meaning |
|---|---|---|
| `throttled_ms` | 1.55 % of wall | CPU held 160 MHz for **98.5 %** of the run |
| `loops` | 97.4 Hz | ~100 Hz loop, as read |
| `loop_busy_ms` | 1.34 % of wall | the loop does work 1.3 % of the time |
| `panel_busy_ms` | 0.89 % of wall | 62 refreshes/h, `ref_full` = **0**, nearly all `ref_window` |
| `ble` | 2 in 765 of 777 rows | link connected all day |

**Real work took ~2.2 % of the day.** The rest went on idling at 160 MHz in
`delay(10)`, plus the radio. Not one full panel refresh in 13 hours -- the panel
is not where the power goes on a stationary day.

**Stationary makes 14.6 h a ceiling**, not a trail expectation: a walking hiker
pays for viewport resets this run did not.

The three-day (72 h) endurance target, the 9.0 mA budget it implies, and the
routes to it live in [`power-plan.md`](power-plan.md). Run 1's full record is in
that file's Runs section.

## A connected BLE link does NOT survive 10 MHz (corrected 2026-08-16)

**This section previously claimed the opposite. It was wrong, and the wrong
version is what justified two flashes that both hung the device.** The
correction is kept in place of the claim rather than deleted, because the bad
inference is the lesson.

**Measured on hardware 2026-08-16, with a control run.** Two runs, same rig
(`tools/blefakephone.py` sending a fixed position, serial captured throughout):

| Build | Result |
|---|---|
| Throttle split (`158a2bc4`) | 1 fix received, then the link died. `[PWR] Going to low-power mode` at 12856 ms, then **total serial silence** for the rest of the run. Never recovered, not even after the 20 s supervision timeout should have dropped the link and restored full clock. Hung. |
| Logging build (`40cc5087`), control | **22 fixes** over ~2 minutes, link held throughout, device still logging after the central left. |

The control is what makes this conclusive: the rig is sound, so the difference
is the firmware. **Throttling to 10 MHz while a central is connected kills the
link and hangs the device.**

### What the old evidence actually was

The refuted claim came from reading `power.csv`: one boot logged 466 of 513
minute rows with `cpu_mhz=10` and `ble=2` together, ~7.8 hours, and `ble=2`
means `connIntervalMs() > 0` (`src/PowerLog.cpp:25-27`).

That is not evidence of a healthy connected link at 10 MHz. `connIntervalUnits_`
is cleared in `onCentralDisconnect()` (`BlePositionServer.cpp:709`), which runs
from NimBLE's disconnect callback -- so if the link dies in a way that callback
never services, the field stays non-zero and `ble` keeps reading 2 with nothing
connected. Which is exactly the state the 2026-08-16 runs produced.

**The lesson, not the number:** a counter derived from a cached field is only
as good as the path that clears it. `ble=2` proves the device *believes* a
central is connected, and nothing more. Anything built on that belief needs a
second, independent signal -- traffic arriving, in this case.

## (superseded) A connected BLE link survives 10 MHz

**Measured on hardware, found 2026-08-15** in `power.csv` data that was already
on the card -- no run was made for it.

One boot logged **466 of 513 minute rows with `cpu_mhz=10` and `ble=2` at the
same time**, about 7.8 hours. `ble=2` means `connIntervalMs() > 0`
(`src/PowerLog.cpp:25-27`), so that is a live connection, not advertising.

This does **not** contradict the `NimBLEDevice::init()` finding below. That one
is about *entering* low-power mode before init; this is about steady state with
a connection already up. Both hold.

Two limits on the same boot, so it is not over-read: it was **not the map
screen** (different heap profile, and `MapActivity::preventAutoSleep()` would
have pinned the clock), and it contains **two charging jumps**, so its apparent
3.0 mA draw is contaminated and is not a throttled-draw figure. Only the
link-survives-10-MHz claim comes out of it.

## Where the power goes on the map screen -- read off the code

**Read, 2026-08-11. None of this is measured**; it is the list a measurement
run should try to confirm or kill, ordered by how much it is suspected to cost.
`power-plan.md` carries the actions.

**1. The BLE controller never sleeps its radio.**
`sdkconfig.default:947` -- `# CONFIG_BT_CTRL_MODEM_SLEEP is not set`, with
`CONFIG_BT_CTRL_SLEEP_MODE_EFF=0` and `CONFIG_BT_CTRL_SLEEP_CLOCK_EFF=0`
(`:951-952`). Without controller modem sleep the BT baseband stays powered
between connection events instead of powering down and waking for each one.
This is a `custom_sdkconfig` entry (`platformio.ini:85`), not a code change.
(Answered 2026-08-19: the X4 has no external 32.768 kHz crystal and cannot --
see "The X4 cannot have a 32.768 kHz crystal" above -- so `MAIN_XTAL` is the only
low-power clock mode available on this board.)

**2. No ESP-IDF power management at all.** `sdkconfig.default:1634` --
`# CONFIG_PM_ENABLE is not set`. So there is no dynamic frequency scaling and
no tickless idle; the CPU runs at whatever `HalPowerManager` last set, and the
idle task waits at that clock.

**3. The map screen holds full clock and the 10 ms loop for the whole ride.**
`MapActivity::preventAutoSleep()` returns `BlePositionServer::isRunning()`
(`src/activities/map/MapActivity.cpp:768`), and `src/main.cpp:719-723` resets
`lastActivityTime` and calls `setPowerSaving(false)` on it every iteration.
The end of `loop()` then always takes the `delay(10)` branch -- the
`delay(50)` + `setPowerSaving(true)` branch is unreachable while the map is
up. `PowerTelemetry`'s `throttled_ms` is the counter that proves or refutes
this on hardware: it should read 0 for a whole ride.

**4. ~100 wakeups a second, each with two ADC reads.**
`InputManager::update()` samples both button-ladder pins every call
(`freeink-sdk/libs/hardware/InputManager/src/InputManager.cpp:137,144`), and
`main.cpp` calls it once per iteration. In hike mode a fix arrives every 10 s,
so that is roughly a thousand ladder samples per useful event.

**5. Advertising parameters are left at the NimBLE default.**
`BlePositionServer::begin()` sets a service UUID, a scan response and a name
(`lib/BlePositionServer/src/BlePositionServer.cpp:301-317`) but never
`setMinInterval`/`setMaxInterval`, and never a TX power. A device sitting with
the map up and no phone connected therefore advertises at the default rate
indefinitely. The exact default interval is unverified.

**6. Panel refresh cost is unknown.** A full refresh is the single most
expensive event the device has and nothing has measured it in mA or in joules.
`MapFollow::kMaxPartialMoves = 12` decides how often one happens
(`src/activities/map/MapFollow.h:41-45`) and is still untuned, as its own
comment says. `PowerTelemetry`'s `ref_*` and `panel_busy_ms` counters now make
the *frequency* half of this measurable per ride.

## Connection parameter requests while connected -- shipped as an improvement, measured as a regression (T6.2, 2026-08-13 -> fixed 2026-08-14)

Item 5 above is about advertising with nobody connected; this is its cousin
for the connected-idle case docs/ble-review-2026-08.md's "Power" bullet
flagged: "device never requests connection parameters... connected-idle runs
at the phone's 30 ms interval to carry 1 write/s -- ~33 radio events/s".
`serviceAdvertising()` (`lib/BlePositionServer/include/BlePositionServer.h:154`)
takes a `transferActive` bool and calls `serviceConnParams()`
(`lib/BlePositionServer/src/BlePositionServer.cpp:756`, T6.2) whenever a phone
is connected, requesting one of two parameter sets. **Read off the code**, T6.2
shipped:

- **Idle set** -- 24-40 units (30-50 ms), latency 9, timeout 600 units (6 s).
  Requested 5 s after connect, or 5 s after a transfer ends, whichever the
  code is timing (`connParamsQuietSinceMs_`).
- **Fast set** -- 12 units (15 ms), min and max the same value, latency 0,
  timeout 400 units (4 s). Requested the tick a file transfer begins
  (`MapTransferReceiver`'s `active_` flag, read via `Status::active`).
  **It was 12-24 until 2026-09-03, and the window was the defect.** The central
  owns the parameters, the phone had already asked for 15 ms with
  `requestConnectionPriority(HIGH)`, and this request named 30 ms as an
  acceptable answer -- so the link settled at 30 and the transfer rate halved.
  Measured 3.9 kB/s before, 13.6 kB/s after (with MTU 517 alongside it):
  `../../../docs/ble-map-transfer-protocol.md`, "Two levers".
  **Open -- needs measurement:** what closing the window to a point costs in
  idle power. The throughput side was measured, the power side was not.

T6.2's own justification for the 4/6 s timeouts was `(1 + latency) *
maxInterval * 2` -- 60 ms and 1000 ms worst case respectively -- against the
requested timeout. That arithmetic is correct for *missed connection events*
and says nothing about the peripheral being unavailable for **seconds**, which
is the failure mode that actually showed up.

**Measured on hardware, 2026-08-14, from the maintainer's live ride** (session
log pulled off the phone,
`/sdcard/Android/data/org.explorink.gpsbridge/files/explorink-gps-20260814-145110.jsonl`):

- **57 disconnects, 57/57 `gatt_status: 8`** -- Android's `GATT_CONN_TIMEOUT`,
  HCI reason `0x08`, supervision timeout. Not one disconnect from any other
  cause.
- **Zero `gatt_stack_dead`, zero `link_dead`** -- the app's own 37 s dead-link
  verdict never fired, so this was not a software timeout; the link died at
  the link layer.
- `gatt_timeout` 119 and `gatt_late` 119, exactly equal: every timed-out
  operation eventually got its late callback, 5.9-7.2 s after being issued.
  The device always answered, just late -- overrunning the 3 s command
  budget, not the 10 s transfer budget.
- **The 4 s request was being applied by the phone.** Parameter sets reported
  by `onConnectionUpdated`: `interval=24 latency=0 timeout=400` 34x,
  `interval=24 latency=9 timeout=600` 28x, plus the phone's own
  `interval=12 latency=0 timeout=500` 173x.
- **29 of the 57 disconnects happened during an open fetch; 28 happened with
  no fetch in flight at all** (i.e. against the idle set) -- not only a
  render-collision story; a 4 s supervision timeout is simply too short for a
  moving vehicle.

**The fix (this section, 2026-08-14):** both timeouts raised to 2000 units
(20 s), and `kConnParamsIdleLatency` lowered from 9 to 4
(`lib/BlePositionServer/include/BlePositionServer.h`, see the comments on
`kConnParamsIdleTimeoutUnits`, `kConnParamsFastTimeoutUnits` and
`kConnParamsIdleLatency` for the full arithmetic). 20 s clears the
maintainer's stated worst case -- a map render plus panel refresh must be
assumed to reach 10 s -- with a 2x margin (2.7x against the slowest render
measured on the bench, a 7463 ms rung-0 frame: parent repo,
`docs/render-gate/stream-crc/manifest.json`, `"renderMs": 7463`, and
`docs/street-labels-plan.md:82`. That is a render-gate figure, not a number
from the 2026-08-14 ride, and it is not recorded in this submodule's
`docs/place-labels.md`); stays inside
the BLE supervision-timeout range (0x000A-0x0C80, 100 ms-32 s) with 12 s to spare;
and sits 10 s below Android's own 30 s ATT transaction timeout, past which
Android tears the bearer down itself regardless of what this device asks for.
Latency was lowered because its power saving was never measured (the H8 power
soak, `docs/ble-fix-plan.md`, never ran) while its cost -- more
legitimately-skipped listens for a marginal-RF hiccup to stack on top of -- is
real; it was not, on this evidence, the mechanism of the outage (latency 9's
own worst-case gap was 500 ms, nowhere near even the old 6 s timeout).

**Cost of the fix:** a larger supervision timeout means the device believes a
departed phone is still present for longer before `onCentralDisconnect` fires
and `resetAdvertisingPhase()` restarts the two-phase advertising clock
(T6.1, `kFastAdvertisingMs = 30000` at
`lib/BlePositionServer/include/BlePositionServer.h:443`). Worst case, that is
now up to 20 s of "still connected" instead of 4-6 s -- 14-16 s later into the
30 s fast-advertising window than before this change, ~50 s total from actual
departure to falling back to slow advertising instead of ~36 s.

Both are requests, not commands: `onConnParamsUpdate()`
(`BlePositionServer.cpp:164-169`) logs whatever interval/latency/timeout the
phone actually granted, which may match neither set -- the applied-params
evidence above (400 applied 34x, but the phone also kept its own 500 173x)
shows a central is not obliged to honour every request. **Open, needs a ride
with the Android app:** whether the new 20 s timeout actually stops the
disconnects (this fix is unverified on hardware as of this write-up), and what
connected-idle current draw looks like with latency 4 instead of 9 -- exactly
the numbers `power.csv`/`stats` above can catch once one is run with this code
on.

## The fast set asked for a range, and Android picked its slow end (2026-08-20)

**Measured on an X4 against an S24**, one wallet document over BLE, phone-side log and
device serial captured together.

The transfer-active request was `12-24 units` (15-30 ms). A connection parameter request
is a **range**, and the central picks: Android picked 24. The device serial says it
plainly, with this device's own 20 s supervision timeout as the fingerprint that the
value came from *this* request being honoured rather than from the phone changing its
mind:

```
conn params: requested fast set (12-24 units, latency 0) for a transfer in flight
conn params: interval 12 units (15 ms), latency 0, timeout 500
conn params: interval 24 units (30 ms), latency 0, timeout 2000
```

Throughput follows the interval one for one, inside a single transfer:

| file | size | interval in force | rate |
|---|---|---|---|
| manifest | 46 kB | 30 ms | 4.03 kB/s |
| fit page | 47 kB | 15 ms | **7.27 kB/s** |
| fit planes | 141 kB | 15 ms | **7.56 kB/s** |
| detail page | 188 kB | 30 ms | 3.89 kB/s |
| detail planes | 141 kB | 30 ms | 3.89 kB/s |

So **the "fast" request was what halved the transfer.** The phone had already negotiated
15 ms through its own `requestConnectionPriority(HIGH)`; every `begin` frame then handed
the central permission to go back to 30 ms.

**The fix:** `kConnParamsFastMaxUnits` is 12, the same as the min. A single-value range
has no slow end to pick.

**What it costs, stated rather than waved away.** A central that will not schedule 15 ms
used to be able to grant 24 (30 ms); now it rejects the request instead, and the link
keeps whatever is already in force. With no app-side `CONNECTION_PRIORITY_HIGH` that can
be the idle set at up to 50 ms, which is *slower* than the old worst case. There is no
retry either: the request fires once per transfer-begin edge, and a NimBLE rejection
shows up only in NimBLE's own log because `updateConnParams` returns void. Acceptable
today because the Android app holds HIGH for the whole queue; not acceptable for a client
that does not.

**iOS, written down now rather than discovered later.** Apple's QA1931 wants
Interval Max >= Interval Min + 15 ms, so a single-value request is outside what an iPhone
accepts. A CoreBluetooth client needs its own priority equivalent, or this constant needs
a second value for that case.

Two things this cost before it was found, both worth keeping in mind next time:

- **A phone-side fix was tried first and measured *worse*.** Holding
  `CONNECTION_PRIORITY_HIGH` for the whole queue instead of per asset is correct on its
  own terms and is in the app now, but 582 kB in 143.8 s is 4.05 kB/s against 4.67 kB/s
  for 575 kB in 123.2 s -- because the device kept overriding it. The central cannot win an
  argument with a peripheral request it is willing to honour.
- **The first diagnosis was wrong, and the log said so.** The 30 ms line was read as the
  *idle* set winning a race with the fast one. It was not: the idle set carries
  `latency 4` and that line says `latency 0`. Read the whole line, not the number that
  matches the hypothesis.

Still open: how much of a real ride's disconnect behaviour changes with a 15 ms interval
held for a whole multi-megabyte transfer. The supervision-timeout arithmetic is
unaffected ((1+0) * 15 ms * 2 = 30 ms against 20 s), but battery cost at 15 ms held
longer has not been measured.

## Letting the map screen throttle hung the device solid (2026-08-16, reverted)

**Measured on hardware. The attempt is reverted; the finding is not.**

`preventAutoSleep()` answers two questions with one bool -- "do not sleep me"
and "do not slow my clock". Run 1 priced the second: the map held 160 MHz for
98.5 % of an 11.4 h day while the loop did real work 1.3 % of the time. The
obvious fix is to split the bool so the map can decline the clock pin and keep
the sleep guard (`optimization/07-power-and-lifecycle.md`, step 2).

That was built (`b8b8f307`), flashed, and **hung the X4 solid on first use** --
screen frozen, no recovery but the ROM bootloader.

**The cause was already written down in this file, one section below.**
`NimBLEDevice::init()` hangs in low-power mode. `main.cpp` guards the two
`CMD:` entry points into the map for exactly that reason and says so in a
comment. The split let the map screen throttle *while it was up*, so any path
that touches NimBLE at 10 MHz -- entering the map, an advertising restart, the
handover to `TileSyncActivity` -- meets the documented hang. The attempt put
`kickFullClock()` on the render entry points and left every BLE path
unguarded.

So the finding is not "the split cannot work". It is:

- ~~**The clock must be at full speed across anything that touches NimBLE**,
  not just anything that draws.~~ Too narrow. The rule is about the **bus**,
  not the call site -- see "Why 10 MHz breaks BLE" below.
- ~~**The steady-state link is fine at 10 MHz**~~ -- **refuted 2026-08-16 by
  attempt 2 and its control run.** The ~7.8 h of `cpu_mhz=10` with `ble=2` was
  a device believing it was connected, not a healthy link. See the corrected
  section above.
- **A supervised bench check comes before any long run.** This hang appeared
  within minutes of the first real use; a day-long run would have been lost to
  it. Still true, and the only bullet here that survived.

Next attempt: raise the clock before `BlePositionServer::begin()`, before
advertising restarts, and across activity transitions that own the peripheral,
then prove on the bench that entering the map and restarting advertising both
survive at 10 MHz -- before anything runs for hours.

## The map throttles to 80 MHz (2026-08-17)

**Built and bench-verified on hardware.** The third attempt at the throttle
split, and the first that works. What changed is not the guard but the floor.

`preventAutoSleep()` used to answer two questions with one bool. Now there are
two, and **safety lives in neither of them**:

| Method | Question | Map screen |
|---|---|---|
| `preventAutoSleep()` | do not deep-sleep me | **true** while the BLE server runs |
| `preventThrottle()` | do not slow my clock | **false**, except while work is queued |

`Activity::preventThrottle()` defaults to `preventAutoSleep()`, so every other
activity is unchanged. `main.cpp` keeps two deadlines, `lastActivityTime` for
auto-sleep and `lastFullClockTime` for the throttle; user input resets both.

### The floor is the safety, not the caller

`HalPowerManager::lowPowerFloorMhz()` asks
`esp_bt_controller_get_status()` on **every** throttle and returns
`BLE_SAFE_FREQ` (80 MHz) whenever the controller is enabled, `LOW_POWER_FREQ`
(10 MHz) otherwise. No call site can put the radio in an unsupported state,
whatever it returns, because the HAL refuses.

That is deliberate. The two earlier attempts placed the duty at the call site
and keyed it on an application-level view of the link -- which went stale and
hung the device. The controller's own status cannot go stale.

`setPowerSaving()` also re-applies when the **floor moves under an existing
throttle**: the controller can come up while the device is already at 10 MHz,
which is exactly what entering the map from an idle Home screen does.
`MapActivity::onEnter()` and `TileSyncActivity::onEnter()` additionally raise
the clock before `BlePositionServer::begin()`, closing the window before the
controller is enabled and the floor starts applying.

### Observe with BLE off drops the floor to 10 MHz for free (2026-08-21)

`MapActivity::loop()` now calls `BlePositionServer::end()` while
`screenMode_ == MapScreenMode::Observe` and no transfer is active
(`ble-advertising.md`, "Observe mode: no radio when there is nothing to send
or receive"). `end()` runs `NimBLEDevice::deinit(true)` ->
`nimble_port_deinit()`, which calls `esp_bt_controller_disable()` then
`esp_bt_controller_deinit()`
(`~/.platformio/packages/framework-espidf/.../nimble_port.c:301-319`, `:353-359`
-- read off the pinned ESP-IDF per this repo's own rule, not searched).

That is the exact signal `lowPowerFloorMhz()` reads (previous section): once
the controller reports anything other than
`ESP_BT_CONTROLLER_STATUS_ENABLED`, the floor is `LOW_POWER_FREQ` (10 MHz), no
80 MHz step in between. So an idle Observe session -- panning stopped, nothing
queued in `preventThrottle()` -- already falls all the way to 10 MHz once
`IDLE_POWER_SAVING_MS` elapses, with no change needed here: the floor was
built to read live controller state precisely so a caller does not have to
carry this logic itself.

Before this branch, BLE ran for the whole map session (`onEnter()`/`onExit()`
only), so the controller stayed enabled through Observe too and the map screen
never saw anything below 80 MHz. This branch is the first thing that lets it.

The BLE end()/begin() cycle itself is verified on hardware (maintainer,
2026-08-21): Observe drops BLE and Follow brings it back, no hang. That pass
did not check the clock itself. **Still open:** confirm the log actually
shows `(10 MHz)` rather than `(80 MHz)` during an idle Observe session (same
`[PWR] Going to low-power mode` line the bench runs above grep for), and that
a button press still recovers
cleanly from 10 MHz on the map screen the same way it already does everywhere
else `LOW_POWER_FREQ` applies.

### Drawing still runs at 160 MHz

`MapActivity::renderViewport()` calls `kickFullClock()` first. **That seam
matters and the first bench run proved it**: the guard was originally only on
`renderCurrent()` and its siblings, and a 10.6 s viewport reset slipped through
via one of `renderViewport()`'s three direct callers. Moving the guard into
`renderViewport()` itself took the identical scene (107,930 points projected)
from **10,576 ms back to 6,075 ms**.

### Bench results

Four runs with `tools/blefakephone.py`, serial captured throughout:

- Throttle engages with a central connected -- `[PWR] Going to low-power mode
  (80 MHz)` -- and the link survives it. **44, 45 and 33 fixes** across three
  runs, device still logging after the central left every time.
- `throttled_ms` **93.8 % of wall** over a 299 s run (`stats`), against 0.02 %
  in run 2. The throttle genuinely engages.
- The clock rises for a render and falls back afterwards, four transitions in
  one run.
- A fresh connect after the device had been running and throttling works.

**Transfers were not exercised on this build.** `preventThrottle()` returns
true while `transfer_.status().active`, so a transfer already under way holds
full clock. But the previous build had no split at all -- it ran at 160 MHz
throughout -- so its two verified transfers say nothing about the new path:
**a transfer that begins while the device is throttled at 80 MHz is untested on
any build.** The bench never produced one, because the test route already had
its tiles on the card.

**What would settle it:** clear a tile from the card, or drive the fake phone to
an area with none, and confirm a transfer starts and completes from a throttled
state.

**Not measured: the saving.** USB charges, so only a full unplugged run prices
it. Run 2's slope was 32.6 mV/h at 24.0 mA with the CPU at 160 MHz all day; the
CPU is the largest remaining component and this halves its clock for ~94 % of
the time.

**A note on the rig:** the laptop's BlueZ stack accumulated failures across
~15 connect cycles in one session, failing at `start_notify` with "Unlikely
Error" while the device log showed a clean connect, subscribe and MTU
negotiation. `bluetoothctl power off; power on` cleared it. Do not read a
host-side GATT error as a device fault without checking the device's own log.

**Verified again from a clean boot on the merged build** (`3c6644c3`):
throttles to 80 MHz at 11.5 s, the central connects **while throttled**, 30
fixes, the clock rises for a render and drops back. That is the state the
device was left in.

### Open: advertising stopped after a long test session

**Observed once, 2026-08-17, not explained.** After roughly 25
connect/disconnect cycles and several reflashes in one sitting, the device sat
on the map screen answering `stats` over serial but **not advertising** -- two
`blefakephone` runs in a row reported "no device advertising the map service".

It is not the laptop: a `BleakScanner.discover()` at that moment saw 44 other
BLE devices. It is not the build either, in any simple sense: a device reset
brought advertising straight back and everything worked.

So something in the advertising restart path does not recover from whatever
that sequence produced. The area already has explicit failure handling --
`advertisingDown_`, `retryAdvertising()`, `serviceAdvertising()` in
`lib/BlePositionServer/` -- so this is a data point against it, not a new
mechanism.

**What would settle it:** reproduce with the serial log running through the
whole cycle sequence and watch `onAdvertisingState()` and the retry path.
Nothing here says whether a rider could hit it -- a ride has far fewer
disconnects than a test session -- but it should not be filed as a rig
problem, because the rig was demonstrably working.

## Observe mode reopened the 10 MHz BLE window (2026-08-22)

The hang below is old news and was fixed where it was found. It came back
through a door nobody had guarded, and it took a rider's device down solid.

**The chain**, every link already correct on its own:

1. Observe mode stops the radio: `MapActivity::loop()` calls `ble.end()` when
   the screen is not in Follow and no transfer is moving bytes
   (`MapActivity.cpp`, the `needBle` block; `map-observation-mode.md`).
2. With the controller disabled, `HalPowerManager::lowPowerFloorMhz()` stops
   returning the BLE_SAFE_FREQ floor -- correctly, there is no radio to protect.
3. So the 3 s idle throttle takes the CPU to **10 MHz** while the rider is
   looking around.
4. Leaving Observe asks for the radio back, and that call site called
   `ble.begin()` **with no clock guard**. `onEnter()` has one, with a comment
   that says exactly why ("NimBLEDevice::init() hangs at a low clock", verified
   2026-08-04). The `loop()` restart path was added later and did not carry it.

**Measured 2026-08-22**, from a serial capture running when it happened:

```
[301252] MAP   render 1817 ms ... heap: 104560 before tile load, 104564 after
[301821] PWR   Going to low-power mode (10 MHz)
[301881] MEM   Free: 104564 bytes, Total: 245892, Min Free: 14684
[301890] BLEPOS begin: start, begun_=0, isInitialized=0
[301893] BLEPOS begin: calling NimBLEDevice::init
```

Nothing after that line, ever. 104 kB of heap free, so this was never an
allocation problem -- the first three hypotheses on the day (heap exhaustion,
the menu backdrop, the new point layer) were all wrong, and the log settled it
in one line.

Fixed by mirroring `onEnter()`'s guard: `powerManager.setPowerSaving(false)`
immediately before that `begin()`.

**The fix's own verification is one reproduction, not a soak.** The rider crossed
Observe -> Follow with a pause longer than the throttle and the device lived;
nobody ran that transition dozens of times or left the device running for an
hour. What would close it: a script that drives the transition 50 times over
`CMD:` and watches whether the log keeps ticking. The alternative -- teaching
`preventThrottle()` about "a BLE restart is pending" -- closes the window
instead of surviving it, and is the better shape if this ever grows a third call
site.

**Why it matters more than a debug note:** a hung X4 cannot be reset by any
button, tested to 25 seconds on the power button
(`../../../docs/device-notes.md`). So this class of bug is field-fatal: the
rider gets the device back when they next reach a computer, and not before.

**How it was reached in practice.** Anything that makes a rider enter and leave
Observe repeatedly crosses this transition many times in a session instead of
once or twice -- panning to look ahead, showing a pin, browsing points. The
`Nearby` menu's `View on map` is the one that made it ordinary
(`nearby-menu.md`): it enters Observe by design, so a rider browsing points
crosses this many times a session. The frequency is what turned a latent bug
into a device that dies in the hand.

## Why 10 MHz breaks BLE: APB, and a lock that is compiled out

**Read off the code 2026-08-16 (ESP-IDF and Arduino core sources), explains
every measurement we have.** This is the mechanism behind both hangs.

1. `setPowerSaving(true)` calls `setCpuFrequencyMhz(10)`
   (`lib/hal/HalPowerManager.cpp:47`, `LOW_POWER_FREQ` at
   `lib/hal/HalPowerManager.h:31`).
2. At 10 MHz the CPU source becomes the crystal, and `rtc_clk_cpu_freq_to_xtal`
   ends by calling `rtc_clk_apb_freq_update(cpu_freq)` -- **APB drops with the
   CPU**. At 80 and 160 MHz the source is the PLL and **APB stays pinned at
   80 MHz**.
3. The ESP32-C3 BLE controller states its requirement as an
   `ESP_PM_APB_FREQ_MAX` lock: taken for as long as the controller is enabled,
   and re-taken before every modem-sleep wakeup.
4. **Every one of those lock sites is inside `#ifdef CONFIG_PM_ENABLE`, and
   `CONFIG_PM_ENABLE` is not set** (`sdkconfig.defaults:1680`). So the
   controller's only defence against a non-80 MHz APB compiles out of this
   firmware, and `setCpuFrequencyMhz()` will pull APB out from under a live
   controller with nothing objecting.

So the rule is not "raise the clock around NimBLE calls". It is:

> **Never take the CPU below 80 MHz while the BLE controller is enabled.**
> 80 and 160 MHz are both PLL-sourced and both leave APB at 80 MHz. 10 MHz is
> not a slower version of the same state -- it is a different bus
> configuration that Espressif never supports outside the PM-lock system.

That also collapses two findings into one. The verified
`NimBLEDevice::init()` hang and the 2026-08-16 steady-state hang are the same
violation; init was simply the first register conversation with the BT MAC, so
it was hit first, back in 2026-08-04.

**Open, and cheap to settle:** whether the failure leaves the CPU hung or only
the controller dead. `power.csv` from the attempt-2 bench boot decides it --
rows continuing past the throttle mean the CPU lived and only the radio died.
The card has not been read since.

**Consequence for the campaign:** the throttle split is not dead, it was aimed
at the wrong floor. An 80 MHz floor while the controller is up is safe by
construction and needs no PM machinery.

## Power-saving mode drops CPU frequency after idle

`main.cpp:638` calls `powerManager.setPowerSaving(true)` after the device has
been idle for a while (no button press, no touch, no tilt, nothing holding
`activityManager.preventAutoSleep()` true). This lowers CPU frequency to save
battery: `HalPowerManager::LOW_POWER_FREQ` is **10 MHz** on X4 (80 MHz on a
PSRAM board, for a reason that is not the radio -- see "A PSRAM board's floor
is 80 MHz too"), and the threshold is
`HalPowerManager::IDLE_POWER_SAVING_MS`, **3 seconds**
(`lib/hal/HalPowerManager.h:29-33`). Confirmed on real hardware via `LOG_DBG`
output: `[PWR] Going to low-power mode`, ~3 s after the last input.

`main.cpp:555` restores full speed (`setPowerSaving(false)`) whenever
`gpio.wasAnyPressed() || gpio.wasAnyReleased() || gpio.wasTouchActivity() ||
halTiltSensor.hadActivity() || activityManager.preventAutoSleep()` is true --
i.e. on the very next iteration after any physical input, before that input's
effect (a menu selection, an activity switch) is even acted on.

### Two tasks changing the clock deadlock inside the Arduino core

`[measured]` T5 S3 Pro board A, 2026-12-14, coredump. `setPowerSaving()` runs on
two tasks: the loop task (the idle throttle above) and the render task, through
`HalPowerManager::Lock` at the top of every `render()`
(`ActivityManager::renderTaskLoop()`). Arduino's `setCpuFrequencyMhz()` is not
safe to run from both at once:

- `triggerApbChangeCallback()` takes `apb_change_lock` once for the BEFORE pass
  and again for the AFTER pass (`cores/esp32/esp32-hal-cpu.c`).
- The SPI driver's callback locks the bus mutex on BEFORE and unlocks it on
  AFTER (`cores/esp32/esp32-hal-spi.c`, `_on_apb_change()`).

So a task between its two passes holds the SPI mutex, and the other, inside its
BEFORE pass, holds `apb_change_lock` and waits for that mutex. The coredump had
`loopTask` and `ActivityManager` stopped in exactly those two places, and the
board sat silent with no reset: neither task watchdog nor panic sees it.

The race existed since the map's frames moved to the render task (T-2024), but
it needed a `render()` to start in the same moment as a loop throttle change.
T-266 step 2 wakes the render task on every marker move and made it minutes.
**Fixed** by `HalPowerManager::freqMutex`, which serialises `setPowerSaving()`
(`lib/hal/HalPowerManager.h`): the same two-board bench that hung in 4 minutes
ran 20 clean minutes on it, a hang abort armed on both (`CMD:LOOPGAP_ARM`,
`input-gestures.md`). **`develop` reached it before T-266 too**, four days
earlier: board A, `a302947c`, 2026-12-10 09:13:54, on the map with no input at
all, during a real-cell drain at 3502 mV. The last lines are a group-age
redraw and two `Restoring normal CPU frequency` lines one millisecond apart:
two tasks in the restore branch at once. Which call the loop task's half came
from is not in the log. 19 min silent,
USB still enumerated, no reset until a `POWERON` with a charger in. `[log
signature; a hang writes no coredump]` ("A real cell on a T5 S3 Pro: the first
try" above). Whether the 2026-10-30 board A freeze on the map
was this deadlock is `[open]`: same symptom, no coredump. Evidence and both
stacks: parent repo `docs/crashes/2026-12-14-t5s3pro-a-step2-hang/`.

ESP-IDF's own answer to the same problem is `esp_pm` power-management locks,
which change the clock from one place and are taken from any task. Arduino's
call is a direct register change with callbacks, and serialising its caller is
the smallest fix that keeps it.

## A PSRAM board's floor is 80 MHz too, and the radio has nothing to do with it

**Read off the code, 2026-09-07.** Two independent rules set the idle floor, and
on an S3 with PSRAM they both land on 80. Turning the radio off does not lower
the clock there.

| board | BT controller up | BT controller down |
|---|---|---|
| X4, X3 (C3, no PSRAM) | 80 (`BLE_SAFE_FREQ`) | **10** |
| T5 S3 Pro, any `BOARD_HAS_PSRAM` board | 80 | **80** |

The two rules:

1. `HalPowerManager::lowPowerFloorMhz()` returns `BLE_SAFE_FREQ` = 80 while
   `esp_bt_controller_get_status()` says enabled, otherwise `LOW_POWER_FREQ`
   (`lib/hal/HalPowerManager.cpp:18-27`). That is the BLE rule, above.
2. `LOW_POWER_FREQ` itself is **80 where `BOARD_HAS_PSRAM`, 10 where not**
   (`lib/hal/HalPowerManager.h:29-33`). That is the PSRAM rule, and it does not
   ask about the radio at all.

The T5 S3 Pro build is a PSRAM build: `[env:t5s3pro]` sets `board =
esp32-s3-devkitc1-n16r8` (on `release/lilygo-t5-s3-pro`), and that board
definition carries `-DBOARD_HAS_PSRAM` with `memory_type` `qio_opi`
(`~/.platformio/platforms/espressif32/boards/esp32-s3-devkitc1-n16r8.json`).
PSRAM is not incidental on this board either: `LgfxEpdDriver` keeps its 8-bit
grayscale canvas there, so PSRAM sits in the hot path of every render.

**Consequence for the GNSS map.** In GNSS mode the map never brings the BT
controller up -- `bleInUse_ = SETTINGS.mapGnssPosition == 0`
(`src/activities/map/MapActivity.cpp`, `onEnter`, on
`release/lilygo-t5-s3-pro`), and `BlePositionServer::begin()` sits behind it.
Rule 1 stops applying and rule 2 takes over at the same number. A radio-down
GNSS session on T5 S3 Pro idles at 80 MHz, exactly like a BLE session. The
radio still costs what it costs; the clock is not part of that saving.

So **M13 in the scoreboard above -- "10 MHz vs 80 MHz idle floor, radio down"
-- is an X4 experiment and does not transfer.** On a PSRAM board there is no
lower clock to compare against. The equivalent question there is light sleep
versus 80 MHz.

### Why PSRAM forbids the crystal

Same shape as the BLE bug in "Why 10 MHz breaks BLE": the defence exists in
ESP-IDF and compiles out of this firmware. Read off the pinned tree,
`~/.platformio/packages/framework-espidf` (`version.txt`: 5.5.2.260206):

1. On S3 the MSPI clock -- the bus that flash **and** PSRAM hang off -- is bound
   to the CPU's clock source: `#define MSPI_TIMING_LL_FLASH_CPU_CLK_SRC_BINDED 1`
   (`components/hal/esp32s3/include/hal/mspi_ll.h:52`).
2. So dropping the CPU to the crystal has to retune MSPI timing in the same
   breath. `esp_clk_utils_mspi_speed_mode_sync_before_cpu_freq_switching()`
   does it -- `if (target_cpu_src_freq <= clk_ll_xtal_load_freq_mhz())
   mspi_timing_change_speed_mode_cache_safe(true)`
   (`components/esp_hw_support/clk_utils.c:30-49`), with the mirror-image call
   after a switch back up.
3. **Its only callers are in `esp_pm`**: `components/esp_pm/pm_impl.c:708` and
   `:715`, plus `pm_c5_flash_freq_limit.c:66,74`. And `esp_pm_configure()`
   returns `ESP_ERR_NOT_SUPPORTED` outright without `CONFIG_PM_ENABLE`
   (`pm_impl.c:435-439`), which this firmware does not set -- same reason the
   BLE controller's `ESP_PM_APB_FREQ_MAX` lock is absent.
4. Arduino's `setCpuFrequencyMhz()`, which is what `setPowerSaving()` actually
   calls, goes straight to `rtc_clk_cpu_freq_set_config_fast()`
   (`framework-arduinoespressif32/cores/esp32/esp32-hal-cpu.c:283`). It has no
   MSPI or PSRAM handling anywhere in the file -- only the APB callback list
   and, on targets with dynamic APB, `rtc_clk_apb_freq_update()`.

So at 10 MHz on a PSRAM S3 the CPU leaves the PLL and MSPI keeps timing tuned
for a clock that is gone. Flash and PSRAM both sit on that bus, so the failure
is not a slow board.

**This is the second subsystem in this firmware whose safety depends on a lock
inside `#ifdef CONFIG_PM_ENABLE`.** BLE was the first. Treat any future
"just throttle harder" idea as needing this check first.

### What is not known

- **Not measured: what a sub-80 clock actually does on a PSRAM board.** The
  reading above predicts a hang or memory corruption rather than a slow device.
  Nobody has tried it. Do not try it on the reference device without an
  archived fallback build (`../../docs/firmware-builds/`).
- **Not measured: what the 80 MHz floor costs on T5 S3 Pro.** Every idle-floor
  number in the scoreboard is X4.
- **Not ours: where the 80 came from.** The `#if BOARD_HAS_PSRAM` arrived from
  upstream CrossPoint in `f42fab1c` ("feat: Add touch coordinate mapping and
  RTOS task yielding", #2481, 2026-07-20) with no comment and no upstream doc.
  The mechanism above is our reading of the IDF, not upstream's stated reason,
  and it agrees with the choice.

## NimBLEDevice::init() hangs solid in low-power mode

**Verified on real hardware, 2026-08-04, reproduced twice identically.**
Entering `MapActivity` (which calls `BlePositionServer::begin()` ->
`NimBLEDevice::init()`, `lib/BlePositionServer/src/BlePositionServer.cpp:253-254`)
while the CPU is still in power-saving mode hangs the device solid: serial
dead, buttons dead, screen frozen on whatever was last drawn. The ROM
bootloader still answers (`esptool` reaches it -- that's a separate,
lower-level thing bootloader entry always resets into), so the device is not
bricked, but the running app is gone until reflashed.

Pinned down with `LOG_DBG` breadcrumbs between every call inside `begin()`:
the last line printed is always `begin: calling NimBLEDevice::init`, then
silence. `begun_=0` and `isInitialized=0` at the top of `begin()` both times
-- this is a cold, first-ever init, not the self-heal deinit/reinit path.

**Why buttons never hit this**: every physical path into Map (Home menu ->
select Map -> confirm) goes through several button presses first, each one
restoring full CPU speed (`main.cpp:555`) before `MapActivity::onEnter()`
ever runs. A programmatic activity switch with no button behind it --
`CMD:GOTO_MAP` (`main.cpp`, the `CMD:` dispatch block) is the first one this
firmware has -- can enter an activity while the CPU is still throttled, and
`NimBLEDevice::init()` does not tolerate that.

**Not fully explained**: exactly which part of NimBLE/BT-controller init
needs full clock speed, or whether it's a fixed timeout vs. a genuine
deadlock. Would need scope-probing the radio init sequence at reduced
frequency to pin down further -- not done, the fix below sidesteps the
question rather than answering it.

## 10 MHz starves a 48 KB serial dump

**Measured on hardware 2026-08-05.** `CMD:SCREENSHOT` and
`CMD:SCREENSHOT_GRAY` both truncated at ~4 KB of 48,000 -- 4288 and 4096 bytes
in two consecutive attempts. Not a `writeAllChunked()` regression: the device was
simply in low-power mode.

At 10 MHz the CDC drain is slow enough that `writeAllChunked()` burns its whole
3-second budget on roughly the first TX-buffer-full (4096 bytes) and gives up.
Serial traffic is **not** "user activity" -- the wake check reads gpio, touch and
tilt only -- so a host that just sends a command talks to a 10 MHz CPU, and the
3-second idle threshold means that is the normal case, not an edge case.

The 100/100 clean result in `docs/debug-screenshot-channel-plan.md`'s gate 2 was
taken on a device being poked by hand, which is why this never showed up there.

### And starves RX outright

**Measured 2026-08-16.** The TX half above is the known one. The receive side is
worse: at 10 MHz the device does not accept `CMD:` at all. A host can write
`CMD:GOTO_MAP` repeatedly for 45 s and see nothing but the 10 s heartbeat log,
while the same command lands instantly in the ~3 s full-clock window after a
reset.

So any tool that drives the device over serial must either send inside that boot
window, or wake the device another way first. `main.cpp`'s handlers call
`setPowerSaving(false)` *after* the line is read, which does not help a line that
never arrives.

With the 80 MHz floor this only applies where the floor does not: screens with
the BLE controller down, Home among them.

**Reproduced on an Xteink X3, 2026-09-09**, so this is not an X4 quirk. Same
shape as the 2026-08-16 run: after the device sat idle on Home,
`CMD:GOTO_MAP`, `CMD:BUTTON` and `CMD:SCREENSHOT` all went unanswered for six
minutes while the 10 s `[MEM]` heartbeat kept printing and the reported free
heap stayed identical to the byte. **That combination reads like a hung main
loop and is not one** -- it is a live device that cannot hear you, and the
session spent those six minutes deciding whether the firmware had crashed. A
button press on the device, then the same commands, worked immediately.

**Do not read a low-power log line as the board's floor.** The same X3 printed
`Going to low-power mode (80 MHz)` on the map screen, which is `BLE_SAFE_FREQ`
because the BT controller was up (`lowPowerFloorMhz()`,
`lib/hal/HalPowerManager.cpp`), not a per-board tier. The X3 has no PSRAM, so
with the radio down its floor is `LOW_POWER_FREQ` = 10 MHz -- and 10 MHz is the
state that starves RX. A session that reads 80 MHz off the map screen and
concludes the board never throttles below it has the mechanism backwards.


### The RX side after idle: observed, not explained

**Observed 2026-08-17, cause open.** Straight after a flash the device answered no
`CMD:` at all -- `CMD:GOTO_MAP` and `CMD:SCREENSHOT` were written three times each
with no reply, while its own `[MEM]` log kept coming out every ten seconds, so the
loop was alive and TX was fine. Pressing a button on the device did not change it.
What worked was resetting the device over DTR/RTS and sending the command inside
the first ~3 seconds of boot (`wake.py`-style: wait for `Entering activity: Home`,
then write).

The boot log shows `[5249] [PWR] Going to low-power mode (10 MHz)`, so the low
clock is the obvious suspect and the symmetry with the TX finding above is
tempting. **It is not proven.** Nothing here isolates the clock: a button press
should have restored full speed and did not fix it, so something else that
survives a press could equally be the cause.

Do not repeat "10 MHz deafens the RX" as fact. What would settle it: send one
`CMD:INFO`-shaped command within a second of a button press (full clock,
`powerManager` not yet throttled) and the identical command after ten seconds of
idle, same cable, same port, and compare. If both fail, the clock is innocent.

Practical consequence either way: **a host that needs the console should reset the
device and talk inside the boot window**, or drive the map screen, which holds the
clock up while BLE is running.

**Reproduced 2026-09-01 on a LilyGo T5S3 Pro (ESP32-S3, not the X4's C3).** Same
shape but not "straight after a flash" -- `CMD:GOTO_MAP` was ignored across
several attempts spanning minutes of idle (heap log kept ticking every 10 s, so
the loop was alive), months after the device's last flash. The same DTR/RTS
reset + send-inside-the-3s-boot-window recipe worked. So this is not a C3-only
or fresh-flash-only quirk -- same symptom on a different chip, after arbitrary
idle time, not just right after upload.

**Third occurrence, 2026-11-03, on an X4 Pro (ESP32-S3).** Same shape again:
`CMD:SCREENSHOT` and `CMD:BUTTON` both answered nothing while the `[MEM]`
heartbeat kept printing on schedule, about ten seconds after a flash. The boot
log read `[5467] [PWR] Going to low-power mode (80 MHz)` -- **80 MHz, not 10**,
because this is a PSRAM board and 80 is its floor. The commands that failed
were all sent after that line; a screenshot taken inside the boot window had
worked a minute earlier.

That is worth recording precisely because it does **not** fit "the low clock
deafens the RX" cleanly: 80 MHz is eight times the clock the original X4
observation blamed, and the symptom is identical. So if the clock is involved
at all, it is **being in the throttled state** rather than any particular MHz
number. The experiment proposed above is still the one that would settle it,
and still has not been run.

One thing that fits the throttled-state reading without proving it:
`docs/serial-button-injection.md` records that an injected press counts as user
input in `loop()` for both the auto-sleep deadline and the CPU throttle. That
explains why a board stays responsive for a long walk through the UI once the
first command lands -- every press un-throttles it again -- and why a board
that has already gone deaf cannot be rescued by sending one, since the press
would have to arrive through the channel that is not listening. It is a
consistent story, not evidence: nothing here rules out a cause that merely
correlates with the throttle.

The recipe worked first try, same as both earlier times: reset with
`esptool --chip esp32s3 --port <by-id> --no-stub chip-id`, then send the
command about 3 s later -- after `Entering activity: Home` (2.4 s on this
board) and before the low-power switch (5.5 s). Sending immediately on reset
is too early: the app is not up and the reply never comes.

**And be careful reaching for a "passive" pyserial reader to watch what the
device says instead.** It appears to reset the board even with `dtr`/`rts` set
false before `open()`: on 2026-11-03 a 12-second capture came back holding the
boot log from `[587]` to `[10009]` and then nothing, on a board that had been
reset by esptool a minute or more earlier -- the shape of a board that booted
*when the port opened*, not one that had been up a while.

**Observed once, and the obvious alternative is not excluded**: the board may
have reset itself seconds before the read for an unrelated reason. What would
settle it: open the port while a known-high `[MEM]` timestamp is ticking and
see whether the timestamps restart from zero. Until then, treat a pyserial
capture as possibly disturbing what it observes, and prefer a tool that already
handles the port (`tools/screenshot_gate.py`, `tools/mapcmd.py`).
## The fix

**Every `CMD:` handler runs at full CPU.** `main.cpp` calls
`powerManager.setPowerSaving(false)` once, right after a line is recognised as a
command, before dispatch. That covers screenshots, `GOTO_MAP` and anything added
later.

Two separate reasons it has to be there, both hardware-confirmed:

- a 48 KB dump starves at 10 MHz (above);
- `NimBLEDevice::init()` (`MapActivity::onEnter()` ->
  `BlePositionServer::begin()`) hangs solid if entered while still in
  power-saving mode after idle (the section above).

The device drops back to low power on its own after the handler returns and the
idle window passes again -- nothing to restore.

Same rule for any *other* programmatic path that switches activities or talks to
the radio without a button press behind it (an automation hook, a BLE command
that switches screens): it needs the same call. This is a class of bug, not a
one-off.

## The BQ27220 already reads current, and throws it away

`BatteryMonitor.cpp:211` reads register `0x0C` (average current, signed mA) and
uses it **only** to decide the sign of `charging`. The public `Status` struct
carries percentage, millivolts, `charging` and `externalPower`, and **no current
field** (`BatteryMonitor.h`, the `Status` fields). Read off the code 2026-09-01,
not measured.

So on a board with this gauge the power campaign needs **no external meter**.
One way to get it is `currentMa` plus a `currentKnown` flag added where `0x0C`
is already read; the firmware took the other way, below.

**Half done, and the better half.** `CMD:BATT` on this branch reads `0x08`,
`0x2C`, `0x0C` and the charger's `0x0B` straight off the bus and answers
`BATT:mv=4102 pct=100 curr_ma=-38 chg=1 gauge=0x55 charger=0x6b`
(`src/main.cpp`, the `BATT` case). A field it cannot read prints `?`. It does
this from our side on purpose rather than adding a field to `BatteryMonitor`,
and it is `env:t5s3pro` only. **So a state can be priced on the bench today, by
hand, with no meter and no SDK change.**

Two things it is not. It is **not in `power.csv`**, so it prices a state
somebody is standing in front of and says nothing about a ride -- which is
exactly what the 2026-09-03 ride needed and did not have. And the sign is TI's:
**positive into the cell**, so a charging board reports the opposite of what
"draw" suggests, and a reading taken over USB is about the charge path.

A logged column was written the same day and dropped unmerged. Two design
points from it are worth keeping whenever it is written for real: the column has
to be **empty rather than 0** on a board with no gauge, because 0 is a real
reading on a rested cell; and `tools/powercsv.py` zips by column name, so a new
column costs an older reader nothing. T-250.

One stale comment to know about, not fixed here: the `CMD:BATT` block explains
its from-our-side approach with "editing freeink-sdk, which is upstream's repo
and whose submodule pointer stays on upstream main". **That stopped being true
on 2026-09-03**, when the SDK was forked -- the same expiry that moved T-247.
The approach is still the right one; only the reason given for it is out of
date.

**And charging can be switched off from the console** since 2026-09-12, which is
what makes a VBUS reading board draw rather than board-plus-charger:
`CMD:CHARGE OFF` (`charge-control.md`), measured at 370 mA charging against
102 mA with charging disabled on the T5 S3 Pro. **With that, a feature can be
priced in minutes**: `power-bench.md` has the A-B-A method and the first
results -- BLE advertising **+11.7 mA**, the frontlight **+29.7 mA at 40 %** and
**+72.4 mA at 100 %**, all at VBUS, all on one binary.

**And there is a second instrument now**, since 2026-09-03: a Joy-IT JT-UM120
USB meter, read with `tools/usbmeter_read.py --live` (parent `CLAUDE.md`, "The
USB meter hangs if you write to it"). It is not a substitute here -- it reads
VBUS with a charger in the path, not the cell -- so it prices a state only where
the charge path is understood. `docs/usb-power-meter.md` has what a VBUS number
does and does not mean.

**The 2026-09-03 ride is what makes this the next thing to do, not a nice-to-have.**
That ride's panel work swung 4x while the gauge's SoC held flat and the voltage
slope swung 3.4x, and with no current column there was no way to read which of
the two was describing the ride -- it had to be argued from the shape of the SoC
steps. A `curr_ma` column in `power.csv` turns per-state attribution from a
day-long discharge into a minute of log ("The T5 S3 Pro's first ride").
That is a small change in `freeink-sdk`, which is upstream, so it is a candidate
for the same PR queue as the frontlight fix rather than a local fork.

Two caveats, both of which decide whether a number means anything:

- The gauge measures **battery** current. A reading taken with USB attached is
  about the charge path, not about what the device draws. Unplug USB and read on
  the cell.
- It needs a cell attached at all. Whether this board has one is **assumed** as
  of 2026-09-01, from conversation rather than from the device -- see
  `gnss.md`, "The experiment was run", for the two free ways to check.

## The gauge is told what cell it is attached to, at boot

Added 2026-11-26, T-2076. Until then a LilyGo T5 S3 Pro reported **58 %** on a
cell the charger had already terminated.

**The mechanism.** A BQ27220 nobody has programmed carries TI's factory
`Design Capacity` and `Learned Full Charge Capacity` of **3000 mAh**, and
`StateOfCharge()` is `RemainingCapacity()` over `FullChargeCapacity()`
(SLUUBD4A 2.21). The LilyGo cell is **1500 mAh** by LilyGo's own parameter
table, so a full pack reads about half. The gauge cannot correct itself here: it
syncs RM to FCC only at a charge termination it qualifies, which needs
`AverageCurrent()` below `Taper Current` (100 mA), while the BQ25896 stops at
`ITERM` = 256 mA -- the current steps 256 mA to zero and `[FC]` never sets. Full
mechanism in the parent repo's `docs/t5s3-power-path.md`, "A full cell reads
half".

**Why it is a boot-time job and not a bench command.** Both boards were
provisioned by hand with `CMD:BATT PROVISION WRITE` on 2026-11-23 and
2026-11-24, and **both were back at 3000/3000 three days later** -- read out of
the data memory itself, not off a register shadow. The gauge returns to its
defaults whenever it loses power, and a rider cannot run a console command.

**What runs.** `gaugeload::tick()` in `src/main.cpp`, one step of the SDK's
`BatteryMonitor::loadDesignCapacity()` per `loop()` iteration. A full run is
about 8 s and never blocks; a gauge that already matches retires the tick for
that boot. The procedure is the SDK's, the capacity is the board profile's, and
this firmware contributes only the decision to call it and on which boards.
Measured on board B: 3000/3000 at 63 % before, **1500/1500 at 95 %** after.

**`FullChargeCapacity()` lags the data memory by minutes.** It is loaded from
there "on initialization" (SLUUBD4A 1.1.2), and that reload far outlasts the
status bit that announces the end of the write. Measured 2026-11-26 by polling a second
board on purpose: the write landed at 15:03, `fcc` still read 3000 at 15:05:11
and read 1500 at 15:07:55 -- **between 1.9 and 4.6 minutes**. Read inside that
window the loader looks like it writes Design Capacity and abandons FCC, a wrong
conclusion that was acted on for an afternoon. **Never judge a capacity write by
one read taken straight after it.**

The same impatience bites one level earlier: the register read taken the moment
the loader reports done answered `0xFF00` once, printed as `dc=65280 mAh`.
`readCapacities()` retries for up to two seconds and refuses a capacity no cell
in this line has.

So the log states two moments:

```
INF GAUGE: Design capacity load settled in 9318 ms: dc=1500 fcc=3000 mAh (cell is 1500)
INF GAUGE: Capacity after 120 s: dc=1500 fcc=1500 mAh (was 1500/3000)
```

Registers, never a percentage. The first version printed `BatteryMonitor`'s
percentage and read **100 %** while the gauge itself said 63 %, because a
percentage falls back to voltage when the gauge read fails -- the one line meant
to make a silent refusal visible was hiding one.

**The loader seals the gauge** (`Control()` `0x0030` is its last act), and that
locked `CMD:BATT PROVISION` out: it read the CEDV block before unsealing, and a
sealed part answers with plausible bytes and a bad checksum. Two fixes on our
side. The command now unseals to read and re-seals afterwards, so a dry run on a
sealed gauge is not quite read-only and says `unsealed=1`. And
`gaugedm::unseal()` waits **1500 ms** between the key words instead of 5 ms:
both documented key pairs failed at 5 ms while the SDK's own sequence, which
waits 1500 ms between every `Control()` word, got into the same part minutes
earlier. SLUUBD4A 6.1's pair is tried first, against 3.3's normative text, on
the evidence that upstream and Linux's `bq27xxx` table both use it.

**It is gated to the LilyGo T5 S3 Pro, and that gate is measured.** A real X3
was read on 2026-11-26: `CMD:BATT DM 0x929F` answers `u16=0x0BB8`, TI's 3000,
with `0x929D` the same and the gauge **unsealed** -- so a write would go
straight through. The SDK's X3 profiles pass **650 mAh**, the **X4's**
spec-sheet figure with no Xteink source behind it for the X3, and both ship in
the same `env:default` binary. The write is persistent and the gauge learns
`FullChargeCapacity` back down by at most 256 mAh per cycle (SLUUBD4A 1.1.3).
Widening the gate needs an Xteink figure for that cell first -- parent repo,
T-2089.

**Hardware pass, 2026-11-26, one board per environment.** `t5s3pro-b`
(`env:t5s3pro`) went 3000/3000 at 63 % to **1500/1500 at 95 %**, and a later
boot logged `Design capacity load settled in 3 ms` -- the no-op path. The X3
(`env:default`) printed **no `GAUGE` line at all** and its `0x929F` reads
byte-identical before and after the flash, so the board gate is proven rather
than argued. The X4 Pro (`env:x4pro`) boots clean with the tick retiring
silently. The unseal fix was proven on the gauge the loader had sealed:
`BATT_PROV:match dc=1500 fcc=1500 sec=3 writes=0 unsealed=1`.
