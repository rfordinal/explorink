# Input: how a tap, a double tap and a hold are recognised

Written 2026-09-06 after three sessions in a row produced gesture bugs on the
LilyGo T5 S3 Pro's capacitive home key. **Confirmed on the X4 Pro 2026-09-14**,
so it is not one board's problem; the same pass added "How other systems do it",
which reads five foreign implementations against the design proposed here. It is a **design analysis, not a
description of a finished system**: the layering described under "What is wrong"
is what the code does today, and the layering under "The proposed shape" is not
built. Every claim carries how it is known.

`docs/touch-modes.md` is the touch-mode feature this analysis came out of. This
file is about the input layer underneath it.

**Premise, 2026-12-14.** T-2024 moved the map compose to the render task on
2026-09-17, and the loop was thought free of long stalls. T-2032 measured 3 s
gaps the next day, and step 1 of T-266 found the main task still waiting out
every panel refresh: 640 ms on an X4 Pro, 1.1 s on a T5 S3 Pro. T-266 step 2
moved those waits to the render task ("After step 2, 2026-12-14"), and step 5
replaced the home key's filters with one recogniser ("One recogniser,
2026-12-14"). The September `t266-gt911-task` branch is superseded: its
sampling task was not needed, and its recogniser is rebuilt in the app. Its
handover note was deleted with this change and stays in git
(`git show 29316322:docs/input-gestures-handover-2026-09-17.md`).

## What is wrong: gesture recognition is not a layer

`[read]` Tap / double tap / hold / auto-repeat are re-implemented in **six
places**, each with its own timer and its own threshold. Worse, they are stacked,
so one recogniser's *output* is another recogniser's *level input*:

| where | what it recognises |
|---|---|
| `freeink-sdk/.../InputManager.cpp`, `applyStateChange` and the debounce | GPIO/ADC key edges, one global hold timer for the whole bitmask |
| the same file, `updateConfirmBackHold` / `updateConfirmPowerHold` | board-style long presses, emitted as a **fake key level** |
| the same file, `pollGt911` | the GT911 home key's tap and hold |
| `src/main.cpp`, `boardButtonHook()` | the T5 S3 Pro user button and BOOT: edges, a 600 ms hold that repeats every 500 ms, taps-on-release |
| `src/util/HomeKeyRecogniser.h`, fed by `MappedInputManager::pumpHomeKey`; `pumpHintTouch` | a second home-key recogniser over the SDK's edges, plus synthetic key levels for the hint boxes |
| per activity, and `src/util/ButtonNavigator.cpp` | long press by polling a held time, and auto-repeat |

Two terms, because the rest of this file needs them. A **level** is "is this key
down right now". An **edge** is "it changed just now". No layer today owns the
truth about either: not "which keys are down", not "when did that edge really
happen".

### The stacking, concretely

`[read]` `boardButtonHook()` (`src/main.cpp`) is a full recogniser that runs
**inside** `InputManager::update()`. It calls `cycleFrontlight()` from there — a
side effect inside the sampler — and it publishes its taps as a **synthetic
CONFIRM or BACK level** held for at least three polls and 20 ms, purely so the
SDK's own debounce will accept it. So the chain is: recogniser, fake level, debouncer,
edge, app recogniser. Four layers to express one tap.

### `getHeldTime()` describes the wrong input, three different ways

`[read]` `InputManager::getHeldTime()`
(`freeink-sdk/libs/hardware/InputManager/src/InputManager.cpp:445`) returns
`buttonPressFinish - buttonPressStart`, and `buttonPressStart` is set only when
nothing was already down (`:277`). Consequences:

1. **With nothing down it returns the *previous* press's duration.** That is a
   value about the past, answered as if about the present. It is what made a tap
   on an on-screen hint box read as a half-second hold, once a 600 ms frontlight
   hold had left a big number behind (`docs/touch-modes.md`).
2. **In a chord it returns the first key's duration for every key.** Back pressed
   while Up is held reports Up's hold time, so a long-press-Back feature fires
   instantly.
3. About fifteen call sites read it at arbitrary times, not only on a release
   edge, which is the only frame where it means anything.

### The GT911 home key: edges gated, hold timer not

`[read]` `pollGt911()` reads the key from bit `0x10` of register `0x814E`. The
press/release **edges** are taken only after the buffer-ready gate
(`InputManager.cpp:943`, `if (!(status & 0x80))`), while the **hold timer** runs
from a latched `touchHomeKeyDown` above that gate. The split is deliberate and
the comment says why: a motionless hold stops producing new-data frames, so a
gated timer would never cross `HOME_KEY_LONG_PRESS_MS`
(`InputManager.h:263`, 700 ms).

`[measured]` 2026-09-14, X4 Pro. **That claim is true for the key and false for a
contact**, and the split matters. A held key produces **no frame at all** -- seven
presses, one `0x90` frame each, then silence for the whole 60-90 ms hold. A held
contact produces a new frame **every 10 ms** without pause. So the hold timer
above the gate is not caution, it is the only way the key's hold can be timed;
and any design that assumes "held means frames keep coming" is right about the
glass and wrong about the key.

`[read]` The cost is that `touchHomeKeyDown` (`:957`) is only ever re-synced from
a fresh frame. A **missed release edge** therefore leaves the key latched down,
and the hold fires later from a press that another layer already turned into a
tap. There is no staleness notion at all — unlike the CHSC6x path in the same
file, which self-heals with a release-by-timeout.

`[measured]` **The controller holds a frame until it is cleared, and while it
holds one it produces no other.** M5GFX's GT911 driver (`Touch_GT911.cpp`, in the
M5GFX library the T5 S3 Pro build pulls in) discards the frame and re-reads after
a gap, on the stated grounds that the GT911 keeps the same frame until zero is
written to `0x814E`. Measured on the X4 Pro 2026-09-14 and it is worse than that
wording suggests: in `noclear` mode the status byte sat on **one** frame for
**7.99 s of a 8.00 s capture** -- 1,599 of 1,601 samples -- while the key was
tapped over and over, and **not one of those taps reached the register**. The
frame is not merely stale. It is a lock, and everything that happens behind it is
discarded.

`[measured]` On the T5 S3 Pro a single loop iteration blocks for **seconds**
during a map render, and a windowed panel refresh alone costs ~1,081 ms
(`docs/map-follow.md`, measured over a 4 h 36 min walk 2026-09-05). So the
blocked-loop case is not an edge case on this board.

## What that produces, measured

`[measured]` 2026-09-05, maintainer, on the device: **one double tap on the Home
screen locked the touch panel, opened the map, and lit the frontlight** once the
map had finished rendering. Three gestures from one.

`[measured]` A deliberate double tap regularly read as two separate single taps
against a 300 ms window.

`[measured]` 2026-09-14, maintainer, on the **X4 Pro**: a double tap made while
the map is rendering is regularly read as a single tap, and has to be repeated
many times before it takes. The same double tap on a static screen -- Home,
Settings, anywhere the loop is not blocked -- lands first time. That moves the
fault off one board. It was measured on the T5 S3 Pro first, and the X4 Pro is
the reference device.

`[read]` Two ways a blocked loop eats that tap, and the report matches both.
Either the gap between polls is longer than `HOME_KEY_DOUBLE_TAP_WINDOW_MS`, so
the first tap has already expired into a Select before the second one is read;
or both edges of one tap fall inside a single gap, and the GT911 reports only
the state at the next read, so that tap never existed. Neither needs a second
mechanism to explain the symptom.

`[inferred]` The explanation is a mixture of a missed release edge (which lets a
pending single tap expire into a Select, and leaves the latched hold to fire
later) and more tap events than gestures. **Whether the extra events are contact
bounce or stale frames is open**, and it decides the fix: bounce wants a minimum
press width, stale frames want the frame discarded. Nobody has logged the events.

## What the controller and the loop actually do, X4 Pro, 2026-09-14

`[measured]` All of this is `CMD:TOUCHLOG` and `CMD:LOOPGAP` on one X4 Pro,
serial `b8:1f:3f:d4:89:bc`, sampling at 5 ms. Every capture quoted below carries
zero dropped rows; a lossy one is named as lossy and nothing is concluded from
it.

**The raw files are kept**, with a verdict per capture, in
[`measurements/2026-09-14-gt911-x4pro/`](measurements/2026-09-14-gt911-x4pro/).
Prose that quotes a number nobody can re-derive is folklore with a citation.

### The controller

| what | what it sends |
|---|---|
| nothing touching | no frames at all. Longest observed silence 880 ms, status `0x00`, INT high |
| a contact on the glass | a new frame every **10 ms**, median exactly 10,000 us over 146 intervals, and it does not stop while the finger rests |
| **the capacitive home key, held** | **one frame at the press, then nothing** until the release. Press to first release frame: 60, 65, 65, 65, 75, 85, 90 ms over seven presses |
| any release | exactly **three** `0x80` frames about 10 ms apart, key and glass alike |

`[measured]` **The key is a separate pad, not a screen region.** Its frames are
`0x90` -- ready plus the key bit, contact count **zero**. Contacts near the bottom
edge of the glass report `y` between 773 and 791 of 799 with no key bit, so the
pad sits below the digitizer and is easy to miss: two captures made while the
maintainer believed a finger was on the key contain contacts and no key bit at
all.

`[measured]` **INT is reliable per frame.** Across the two complete captures --
`cap5` and `cap9`, **384 frames** with bit 7 set -- not one appeared with INT
high. It is not exact per *sample*: INT also stays asserted between the frames of
a release burst and while a frame is pending, so 415 samples show INT low with no
ready bit. While a frame is pending and unacknowledged, INT holds low with a
single 5 ms release every 345 ms (28 of them in 8 s, unexplained).

**Corrected 2026-09-14, same day.** This first said "every one of 868 frames",
which counted `cap7` -- a capture this file's own rule marks lossy and forbids
concluding from. 384 is the honest number.

### The loop

`[measured]` `CMD:LOOPGAP` records the interval between successive
`gpio.update()` calls -- the sampler, not `loop()`.

**Measured 2026-09-14, before T-2024.** The map's compose then ran on the main
task, so a frame and a sampler gap were the same thing. Since T-2024 the compose
runs on the render task and the sampler keeps running through it -- the worst gaps
on the map are now the main task's own windowed refreshes (measured 656 to 756 ms
on the two S3 boards, `activity-manager.md`). The numbers below still describe the
panel's cost; they no longer describe the sampler's.

| screen | typical gap | worst single gap |
|---|---|---|
| Home, idle | ~15 ms (265 of 284 in the 10-20 ms bucket) | 78 ms |
| map, steady state | **~53 ms** (547 of 548 in the 50-100 ms bucket) | -- |
| map, plain `redraw` | ~53 ms | **2.80 s** |
| map, opening it (tiles + render + panel) | ~53 ms | **4.34 s** |

The firmware's own log agrees on the last one: `New max loop duration: 4292 ms`,
of which render 2,171 ms and panel wait 1,341 ms.

### The mechanism, end to end, and where it stops being measured

**Corrected 2026-09-14, same day, after the first version claimed more than the
data carries.** Steps 1-4 are measured. Step 5 was an assumption stated as fact,
and it is the step that decides the outcome.

1. `[measured]` The loop's last poll cleared `0x814E`, so the controller is free.
2. `[measured]` The map render blocks the sampler for 2.8 to 4.3 s. **True for
   the build measured, not for the tip: T-2024 moved the compose off the main
   task, and what blocks the sampler now is a windowed refresh, not a frame.**
3. `[measured]` The first edge in that window -- the first tap's `0x90` --
   latches. `cap12` is that capture: the key-press frame sat in the register
   unchanged for 402 samples, 2.01 s, with the finger long gone.
4. `[measured]` Everything behind the lock -- the release, the second tap, its
   release -- is **destroyed**. This is the hard finding: 7.99 s of an 8.00 s
   capture on one frame with repeated taps reaching nothing.
5. `[measured]` The loop returns, reads the surviving frame and clears it, and
   **the controller emits a fresh frame reflecting the current state 10 ms
   later** -- one frame period. `cap12`: cleared at 2,005,001 us, one sample of
   `0x00`, then `0x80` from 2,015,001 us onward.

So: **a gesture made during a render is destroyed down to one edge**, and that
edge is then completed by the controller's re-report. The firmware sees a press
and a release. **One tap** -- which is the reported bug.

**But the controller is not what decides the outcome. The gap after the resume
is.** The press edge sets `touchHomeKeyDownAt` and the hold timer runs above the
ready gate, so what happens next depends on when the next poll lands:

| the poll after the resume | outcome |
|---|---|
| within 700 ms -- the normal 15-53 ms case | the `0x80` is read as a release: **one tap** |
| after 700 ms, because the loop went straight into another render | the hold fires first: **a phantom long press**, and `touchHomeKeyLongFired` then eats the real release |

The second row is not hypothetical. The 2026-09-05 incident recorded further up
this file -- a double tap that locked the panel, opened the map, and lit the
frontlight *once the render had finished* -- is that row, with the 700 ms elapsed
inside the second render.

**Corrected twice in one day, and worth keeping as a lesson.** The first version
asserted step 5 as fact without measuring it. The second retracted it as unknown
and offered three outcomes. The measurement then confirmed the original answer
and showed that both remaining outcomes are real but selected by something else
entirely -- the sampler gap after the resume, not the controller.

`[measured]` **At rest the key is safe, and the margin is 3 ms.** An earlier
version of this section said the key was unreliable on the map screen with or
without a refresh, comparing a 53 ms sampler against a 60-90 ms press. That
comparison is the wrong one and the conclusion was wrong: **a latching controller
cannot lose a press edge**, however slowly it is polled, because the frame waits
in the register.

What can be lost is the **release**, and only when no poll happens between the
press frame and the release: the release is then generated while the press still
occupies the latch, and is discarded. So the criterion is *sampler gap versus
press duration*, not versus anything else. Measured: the map's steady gap tops out
at **56.99 ms** (`measurements/2026-09-14-gt911-x4pro/loopgap-map-open.txt`, the
worst-ten list) against a shortest observed press of **60 ms**. It holds, by
about 3 ms. A slower loop, or a shorter press, breaks it -- and the failure is
not a lost tap but a **phantom long press**, because a missed release leaves
`touchHomeKeyDown` latched and the wall-clock hold timer above the gate fires
`HOME_KEY_LONG_PRESS_MS` later.

### What this rules out

**Not clearing the status and draining later is dead.** It is the obvious
workaround and the measurement kills it: an unacknowledged frame stops the
controller reporting anything at all, so the device would go from losing a
gesture to losing every gesture until something cleared the register.

That leaves one class of fix, and it is the one the redesign already proposes:
**read promptly**, from a task or from the INT line, so no window of that width
ever exists. Every implementation surveyed in "How other systems do it" does
exactly that, and mainline Linux drives this same chip from the interrupt that is
wired to GPIO10 on this board and read by nothing.

## Where the loop waits, 2026-12-12

`[measured]` X4 Pro and T5 S3 Pro board A, `develop` `2b05310a` plus the
instrument below. Raw replies, the bench script and a verdict per file:
`measurements/2026-12-12-loopgap-s3/`.

**The map render is no longer the gap, and `RenderLock` is not either.** Zero
main-task `RenderLock` waits over 2 ms, on both boards, in every run. A full
frame on the X4 Pro leaves the loop at its 57 ms cadence (worst 96 ms over 60
frames). The T-2032 picture -- 3.25 s gaps lined up with compose windows on a
September tree -- does not reproduce on today's `develop`.

**What is left is the panel, driven from the main task.** Every remaining gap
over 300 ms was traced to one shape: a `displayBufferWindow()` called from
`MapActivity::loop()`, and the panel driver waiting for the refresh to finish
before it returns.

| board | caller on the main task | driver wait | gap |
|---|---|---|---|
| X4 Pro | `moveMarker()`, `MapActivity.cpp:7544` | `Uc8279X4Driver::displayFinish()` -> `EpdBus::waitRefreshComplete()` | 0.63 s, every marker move |
| T5 S3 Pro | `moveMarker()`, `MapActivity.cpp:7544` | `LgfxEpdDriver::display()` -> `Panel_EPD::waitDisplay()` | 1.1 s, every marker move |
| T5 S3 Pro | `updateHeaderStatus()`, `MapActivity.cpp:2204` | same | 0.5 to 1.3 s, with no input at all: 17 gaps over 1 s in 10 idle minutes, and every one traced was this call |
| T5 S3 Pro | `updateDebugOverlay()`, `MapActivity.cpp:3231` | same | about 0.5 s per frame; only with `mapDebugInfo` on |
| X4 Pro | `swapChrome()`, `MapActivity.cpp:4645` | `Uc8279X4Driver::displayFinish()` | 0.48 to 0.64 s, once per lock toggle (the padlock in the header) |
| X4 Pro | `showBusy()`, `MapActivity.cpp:1402` | same | 0.57 s, entering or leaving observation mode |
| X4 Pro | `servicePendingPaints()` -> `OptionPopup::processRender()`, `OptionPopup.h:368` | `Uc8279X4Driver::display()`, a full `displayBuffer()` | 0.62 s, opening the map menu |

The last three were found 2026-12-14 and only follow a user action. With no
input the X4 Pro's settled map has no gap over 79 ms; the T5 S3 Pro has its
header refresh (row 3).

A marker move is what a ride mostly is: a fix that does not leave the window
moves the marker, and only every twelfth re-anchors a frame. So on a T5 S3 Pro
the key is deaf for about 1.1 s out of every fix interval.

**And the thumb agrees.** 20 double taps by hand during marker moves on the T5
S3 Pro: 15 toggled the lock, 6 did not (21 attempts in the log). All six are a
gap: four show the press and the release read within 20 ms of each other,
straight after a `marker move` line -- both taps collapsed into one edge inside
the wait; one lost its second tap to a marker move that started just after the
first; one had its second press read 587 ms after the first tap, past the
500 ms window, and the refractory filter swallowed it. No Confirm fired, but
only because all six happened on a locked panel. All six were unlock attempts;
the X4 Pro run below lost 5 of 11 unlock attempts and 2 of 8 lock attempts.
`[open]`, and probably nothing: a miss leaves the state as it was, so the next
attempt is from the same state, and misses cluster on whichever state was
current when the gaps came.

### Thumb counts, 2026-12-14

`[measured]` Build `3d5d5e22` on both boards, home key by the maintainer's
thumb, every event logged by `HKEY`. Extracts with positions removed:
`measurements/2026-12-14-thumb/`.

| test | X4 Pro | T5 S3 Pro board A |
|---|---|---|
| double tap during marker moves (one `pos` every 2 s) | 12 of 19 | 15 of 21 (2026-12-12) |
| double tap on a settled map | 20 of 20 | 20 of 20 |
| hold, 1 s or more | 10 of 10, read 700 to 709 ms after the press | 10 of 10, 702 to 712 ms |
| ten slow pairs, separate taps | no false double over 500 ms | no false double over 500 ms |

**The double tap is reliable when the loop runs.** Every settled-map attempt
passed on both boards, the second tap 160 to 346 ms after the first. The misses
are all during marker moves.

**X4 Pro, the seven misses during marker moves.** Four are the collapse: the
only edge was read 13 to 70 ms after a panel wait ended (three marker moves, one
re-anchor), so both taps fell inside the wait. One is the order problem: the first tap was read before a
wait, the second inside it; after the wait the loop resolved the first tap's
500 ms window before reading the second, so the second landed 650 ms "after"
the first and the refractory filter took it. Two have no second edge at all:
one with no wait anywhere near it, one whose second tap should have fallen in a
wait and was never read after it. A third such loss came on a settled map in
the pairs test. Three lost edges on the X4 Pro and none on the T5 S3 Pro is
`[open]`: a light touch and a dropped GT911 frame look the same in this log.
Two of the seven misses were on an unlocked panel, and there the single tap
fired a Confirm; one of them opened the map menu.

**The double tap window is timed at read, not at the press.** `pumpHomeKey()`
stamps `now` when it reads the edge (`MappedInputManager.cpp`, the
`wasHomeKeyTapped()` branch), so a wait between the two reads adds to the
finger's own gap. That is the fifth miss above.

**Separate taps: three bands, fixed by two constants.** Both boards, 20 slow
pairs in all:

| gap between the taps | what it becomes | why |
|---|---|---|
| under 500 ms | double tap, toggles the lock | `HOME_KEY_DOUBLE_TAP_WINDOW_MS`, `MappedInputManager.cpp:134` |
| 500 to 1000 ms | one Confirm; the second tap is dropped (`tap_swallowed_refractory`) | the first resolves at +500 ms and arms `HOME_KEY_REFRACTORY_MS` (500 ms, `:143`) from there |
| over 1000 ms | two Confirms | both resolve on their own |

So two Confirms on the key need more than a second between them, and a slow
double tap (430 to 460 ms was seen) sits 40 to 70 ms from becoming a Confirm.
The maintainer's own pairs aimed at 0.7 s spread from 0.35 to 1.2 s: one
gesture, all three bands. Whether the bands are right is a design question for
the redesign, not a defect of today's code.

**One gap is not the panel.** Once a minute or so on the T5 S3 Pro the loop task
sits *ready* in its own `delay()` (`main.cpp`, end of `loop()`) for 0.9 to 1.1 s:
runnable, and not run. The render task shares its core and its priority
(`ActivityManager::begin()`: core 1, priority 1), which should time-slice.
Named on 2026-12-14: it is a map compose on the render task holding a priority
it inherited from the LoRa task ("On the boards, 2026-12-14").

What this means for the plan: a GT911 reader task would read through all of the
above, and moving the panel wait off the main task would remove it for every
input, buttons included. Which comes first is T-266's step 3 decision.

### After step 2, 2026-12-14

`[measured]` The map's window pushes now run on the render task
(`activity-manager.md`, "What still runs on the main task"). Firmware
`fcca7f6a`, same bench (`pos` every 2 s), both boards at once, 20 minutes:

| board | worst loop gap before | after | gaps over 100 ms after |
|---|---|---|---|
| X4 Pro | 640 ms, every marker move | 135 ms | 1 in 22,761 samples |
| T5 S3 Pro board A | 1.1 s, every marker move | 143 ms | 22 in 21,426 samples |

`RenderLock` waits stayed at zero. The 100 to 143 ms gaps are unnamed: the
gap trace starts at 300 ms.

`[measured]` Thumb, same build, same bench, one board at a time, 8 minutes each
(`measurements/2026-12-14-thumb/`, the `*-step2-*` files):

| | X4 Pro | T5 S3 Pro board A |
|---|---|---|
| double tap during marker moves | 38 of 40 (step 1: 12 of 19) | 20 of 20 (step 1: 15 of 21) |
| second tap after the first | 144 to 352 ms | 179 to 412 ms |
| worst loop gap over the run | 89 ms | 273 ms |
| double tap to the `BTN` toggle line | 38 to 70 ms | 131 to 251 ms |

**No miss was the loop.** Both X4 Pro misses are one tap of the pair landing on
the panel edge (`touch tap at (0.99, 0.42)` and `(0.99, 0.49)`), not on the key;
the key saw one tap and fired a Confirm. Nothing is lost between two reads any
more: every key edge the GT911 raised was read.

**The T5 S3 Pro's worst gaps are the toggle itself.** Nine of the ten gaps over
200 ms end 14 to 20 ms after a `Home key: touch` line, and each starts at the
second tap's read; the tenth, 211 ms, has no toggle near it and is unnamed. In between, `toggleTouchLock()` (`main.cpp`) runs
`SETTINGS.saveToFile()` on the loop task: an SD write, 131 to 251 ms there
against 38 to 70 ms on the X4 Pro. It costs nothing to the gesture, which has
already resolved, and stays under step 3's 300 ms gate. Why the T5 S3 Pro's
card write is three to four times slower is `[open]`.

### `CMD:LOOPGAP_ARM <ms>`: a hang leaves a coredump

A loop that stops for good leaves nothing: no panic, so no coredump, and the
task watchdog does not watch `loopTask` (a T5 S3 Pro sat silent 2.5 minutes,
2026-12-14). Armed, the `gapwatch` task on the other core calls `abort()` once
the sampler has been silent longer than `<ms>`, and the panic handler writes
every task's stack. `0` disarms; a reset disarms too. It found the
`setCpuFrequencyMhz()` deadlock (`power-management.md`, "Two tasks changing the
clock deadlock inside the Arduino core") on its first armed run. Devel only,
same flag as the rest of this block, and off until asked for: another screen
may legitimately hold the loop for long.

## One recogniser, 2026-12-14

`[read]` Built in T-266 step 5 and host-tested; `[measured]` on both boards
the same day (below).
`src/util/HomeKeyRecogniser.h` decides tap, double tap and hold. It is fed once
per frame by `MappedInputManager::pumpHomeKey()` with the three edges the SDK
reports (`InputManager::pollGt911`: press, short release, the 700 ms hold).
Host test: `test/home_key_recogniser`.

It lives in the app, on the loop, because T-266 step 3 found no need for a
reader task (worst loop gap on the map 89 ms on an X4 Pro, 273 ms on a T5 S3
Pro, "After step 2" above), and the SDK stays a mirror
(`docs/freeink-sdk-fork.md`).

| rule | value | why |
|---|---|---|
| double tap | second **press** within 500 ms of the first release | decided on the down edge, as Android's `GestureDetector` calls `onDoubleTap` on the second `ACTION_DOWN`; a press inside the window wins however late its release (CrossPoint's second-contact rule) |
| late press | forgiven up to 300 ms past the window, if the previous poll was inside it | the press is seen only at a poll; bounded so a T-2032 stall cannot make a lock toggle of two separate taps |
| single tap | Confirm once the window runs out; dropped if older than 1.5 s from its release | a Confirm acts on what is under the cursor, and after a stall that has moved |
| double tap, hold | counted until `main.cpp` takes them; never age | a mode toggle stays the toggle the rider asked for, and a blocking sub-loop that pumps `update()` can no longer lose one (failure inventory item 3) |
| press that made a double tap | its hold and its release emit nothing | one press, one gesture |
| after a lock toggle | the rest of the glass contact in that frame is dropped (`HalGPIO::suppressTouchContact()`) | a thumb on the panel edge beside the key must not tap through an unlock |
| refractory window | **gone** | no phantom raw tap in 60 thumb pairs on 2026-12-14; it swallowed real taps |
| board without the double tap | tap fires on release, hold passes through | unchanged from before |

The three bands in "Thumb counts" are replaced. Release to next press under
500 ms is a double tap; over it, two Confirms, each after its own window.

**Behaviour that changed, on purpose.** A tap and then a hold whose press lands
inside the window is now a lock toggle: the press resolves the double tap and
the hold is swallowed. Before, it lit the frontlight and dropped the Confirm. A
triple tap is a double tap and a Confirm, and the Confirm selects after an
unlock. A double tap made inside a blocking sub-loop toggles when the sub-loop
returns, not inside it.

**Open:**

1. **A lost release still becomes a hold.** When the GT911 drops the key-up
   frame, the SDK's level stays down and its hold fires 700 ms after the press.
   The edges are a press and then silence, the same as a real hold, so no
   recogniser over edges can tell them apart. The `hold_ignored` guard covers
   only a skipped pump. This is the 2026-09-05 shape, and it stays open until
   the key level is read with its own time (the step 4 reader).
2. **Key and glass in one frame: they do come together** (X4 Pro, below:
   `home key pressed` and `touch pressed` 1 ms apart, the glass contact at
   `(0.99, 0.41)`). So the contact drop after a toggle has something to catch.
   It covers that frame only; a thumb still on the glass after it is a new
   contact.
3. **No lower bound on the interval** (Android's 40 ms). Not needed so far: no
   bounce seen. A bounce would now read as a double tap.
4. **Timing is at the read, not at the press.** The late-press credit bounds
   the error; it does not remove it.

### On the boards, 2026-12-14

`[measured]` Build `29316322`, the maintainer's thumb, marker bench (`pos`
every 2 s), one board at a time. Extracts: `measurements/2026-12-14-thumb/`,
the `*-step5-*` files.

| | X4 Pro | T5 S3 Pro board A |
|---|---|---|
| double tap during marker moves | 19 of 21 | 18 of 20, then 10 of 10 |
| hold, 1 s | 5 of 5, read 697 to 710 ms after the press | 5 of 5 and 3 of 3, 704 to 720 ms |
| Confirm instead of a double tap | 2 | 0 |
| `hold_ignored`, `confirm_stale` | 0 | 0 |

**Every miss was before the recogniser.** Each key edge the SDK reported came
out as the gesture it was. Two misses had no second edge at all, key or glass,
with the loop running (the Confirm resolved on time, 505 ms after the release).
Two landed on the glass beside the key, `(0.99, 0.43)` and `(0.99, 0.53)`. On
the X4 Pro both misses fired a Confirm and opened the map menu, which the
maintainer closed with Back; that is the cost of a missed second tap, and
nothing on our side of the SDK can see it.

**The 839 ms gap is the render task's compose.** `[measured]` T5 S3 Pro, second
run: one loop gap of 839 ms, and the trace caught the loop task *ready* in its
own `delay()` (`main.cpp`, end of `loop()`) at 331 and 731 ms into it. It ends
17 ms before a 924 ms map compose on the render task finishes (z13, 430 ways,
`t5s3pro-step5-839ms-gap-context.txt`). So the "ready for a second, once a
minute" gap of step 1 ("Thumb counts, 2026-12-14") is a compose. Earlier
benches did not show it because they composed at z1 to z5, in under 300 ms.

Both tasks run at priority 1 on core 1, and the pinned IDF time-slices equal
priorities (`FreeRTOSConfig.h`, `configUSE_TIME_SLICING 1`), so the loop should
get a tick in turn. It does not, and the reason is **priority inheritance that
outlives the mutex it came through**.

`[measured]` `afb833b1`, 30-minute marker bench at z13, no thumb: one 765 ms
gap, and `GAPTRACE` (which since this pass names the task on the loop's core
and its priorities) read `ActivityManager/3/1` both times: the render task at
current priority 3 on base priority 1, loop ready at 1
(`measurements/2026-12-14-thumb/t5s3pro-gaptrace-inheritance.txt`). The other
151 composes, four of them over 800 ms, cost the loop nothing.

`[read]` How the 3 gets there and why it stays:

1. The render task holds `renderingMutex` (`RenderLock`) for a whole compose
   (`ActivityManager.cpp`, `renderTaskLoop`).
2. Inside it, it reads tiles from the SD card. On the T5 S3 Pro the card shares
   one SPI bus with the SX1262 (`main.cpp`, "The SD card and the SX1262 share
   one SPI bus"), so both sides take the same bus lock.
3. `LoraService` runs at priority 3 (`main.cpp`, its `xTaskCreatePinnedToCore`).
   When it waits for the bus while the render task holds it, the render task
   inherits 3.
4. FreeRTOS drops an inherited priority only once the holder holds **no** mutex
   at all (`tasks.c`, `xTaskPriorityDisinherit`, "Only disinherit if no other
   mutexes are held"). The render task still holds `renderingMutex`, so it
   stays at 3 until the compose ends, and the loop at 1 does not run.

So the gap needs radio traffic during a tile read, which is why it is rare and
why no bench without a mesh around showed it. Any board where the card shares
a bus with a radio that runs above priority 1 has the same shape.

**Point 4 is gone since T-2154: `RenderLock` is a binary semaphore**
(`activity-manager.md`, "RenderLock is a semaphore"). A semaphore is not
counted as a held mutex, so the render task's lift ends with the bus transfer
that caused it instead of with the compose. `[read]` off the pinned FreeRTOS;
the measurement is below.

`[measured]` The fix on three boards, `5c6a25b9`, marker bench (`pos` every
2 s), no thumb:

| board | run | worst loop gap | over 300 ms |
|---|---|---|---|
| T5 S3 Pro board A, z13, mesh on | 30 min, 151 composes, 4 over 800 ms | 246 ms | none |
| X4 Pro | 10 min | 86 ms | none |
| X3 (C3, one core) | 10 min, 77 composes up to 1.17 s, 223 marker moves | not instrumented (no `CMD:LOOPGAP` on `env:default`) | -- |

The X3 row answers the single-core worry: with the loop above the render task
the frames still composed and pushed, no watchdog, no panic. The T5 S3 Pro row
is **not proof of the fix**. The gap needs radio traffic during a tile read,
and the run before the fix also had exactly one in 30 minutes; three mesh lines
in this one show the radio was heard, not that it met a tile read. What the
fix changes is read off the scheduler, not seen: at 3 the loop time-slices
with a render task that inherited 3.

**OpenTrailPaper, the same board, cannot have this gap** (`52feb4f`, read
2026-12-14). Its SX1262 shares the card's bus too, and one recursive mutex
covers both (`src/sd_bus.h`; `src/lora_radio.cpp` takes it per radio transfer).
But three things differ:

| | OpenTrailPaper | ours before the fix |
|---|---|---|
| who reads input | the UI task, which also renders | the loop task; the render task only renders |
| input task's priority | 2 (`main.cpp:676`, `"ui"`) | 1 |
| radio task's priority | 2 (`main.cpp:670`, `"mesh"`), equal to the UI | 3, above both |
| a render that meets input | aborts the frame on a touch IRQ (`ui_dashboard.cpp`, "frame dropped for a touch") | runs to the end |

Whatever the UI task inherits there, input rides along with it, because input
and render are one task. Ours split them in T-2024, so the render task can be
lifted above the input task by a third one. The fix keeps the split and restores
their invariant instead: the task that reads input never sits below the radio
task (`main.cpp`, `kLoopTaskPriority`).

**The fix, and where it stops.** `[read]` The loop task now runs at 3
(`main.cpp`, `kLoopTaskPriority`, a `static_assert` against LoraService's 3): it
preempts an ordinary compose and time-slices with one that inherited from the
radio. Two limits, both found by the review of that change:

1. **A BLE map transfer lifts the render task higher.** The NimBLE host task
   (`configMAX_PRIORITIES - 4`) writes each frame to the card through
   HalStorage's mutex (`MapTransferReceiver.h`, "Threading"), the mutex the
   render task takes for every tile read. A transfer that meets a compose
   leaves the render task at the host's priority for the rest of it, on every
   board, and no loop priority short of WiFi's covers that. Fixed at the
   source in T-2154: `RenderLock` is a semaphore, so releasing the card's lock
   drops what it lent (`activity-manager.md`, "RenderLock is a semaphore").
   Measured below, "The fix under a BLE push, 2026-12-17".
2. **A spin that only calls `yield()` now starves the render task.** At 3,
   `yield()` hands the core to nothing below. The end of `loop()` sleeps a tick
   instead; `CrossPointWebServerActivity`'s `handleClient()` loop still yields,
   so the web-server screen repaints slower while a client sits connected and
   silent. No hang: `Back` is read inside that loop.

This gap is over step 3's 300 ms gate. The 10 double taps of that run still all
toggled; a double tap made inside such a gap collapses to one edge.

### The fix under a BLE push, 2026-12-17

`[measured]` T5 S3 Pro board B, z13, marker bench (`pos` every 2 s) with a
300 KB `blepush.py` repeated beside it, 720 s and 15 pushes per run
(`measurements/2026-12-17-t2154-ble-push/`):

| build | worst loop gap | over 300 ms | `GAPTRACE` |
|---|---|---|---|
| `502ce406`, mutex | 1,205 ms | 1 | `ActivityManager/21/1`, loop ready at 3, in `delay()` |
| `3d981a58`, semaphore, run 1 | 500 ms | 1 | `loopTask/21/3`, running |
| `3d981a58`, semaphore, run 2 | 253 ms | none | none |

**Before: the T-2154 shape, caught.** The 1,205 ms gap starts 13 ms before a
transfer's `MAPXFER done`, while a compose is reading tiles. `[read]` off the
timing and the 21, which only the NimBLE host runs at: the host task's
finish (CRC read-back, rename, delete of the aside, all under HalStorage's mutex,
`MapTransferReceiver.cpp`, the end of the finish path) met a tile read, and the render
task took the host's 21 through that mutex and kept it until the compose ended
1.2 s later (`render 1485 ms ... 1395 ms in the card`). The loop sat ready at 3
the whole time.

**After: no gap over 300 ms names a lifted render task in 30 pushes.**
Consistent with the fix, not proof: at the mutex build's rate of 1 in 15, zero
in 30 happens by chance about 13 % of the time ((14/15)^30), and `GAPTRACE`
starts at 300 ms, so a shorter lift is invisible to it. The fix rests on the
pinned `queue.c` (`activity-manager.md`, "RenderLock is a semaphore").

**But one 500 ms gap of another shape remains, `[open]`.** Run 1, 27 ms before a
`MAPXFER done`: the task on the loop's core is the loop itself, *running* at 21
on base 3. So the loop held a mutex the host task waited for. It went 500 ms
unsampled and was running at the one trace point, 312 ms in; whether it ran the
whole time or blocked first is unknown. It is not starvation, and no addresses are kept for a
running task (`DebugTouchLog.h`, `startGapWatch`), so what the loop was doing is
unnamed. The log is silent between a marker move 1.4 s earlier and the `done`
(`t5s3pro-b-after-run1-gap-500ms.log`). Once in 30 pushes; run 2 had none. To
settle it: the same bench with a trace that samples the loop's PC from the
other core while it runs, or timing around each HalStorage call made on the
loop.

## How other systems do it

`[read]` 2026-09-14, five implementations, each opened in its own source. Short
version: **the shape proposed below is the ordinary one, and today's code is the
unusual part.** Foreign files are cited at the commit that last touched them,
because a line number in an unpinned repo rots.

### Android

`GestureDetector.java` (`aosp-mirror/platform_frameworks_base`, `2091e8f3e2f2`),
`isConsideredDoubleTap()` decides from the **event timestamps**, not from when
the app read them:

```java
final long deltaTime = secondDown.getEventTime() - firstUp.getEventTime();
if (deltaTime > DOUBLE_TAP_TIMEOUT || deltaTime < DOUBLE_TAP_MIN_TIME) return false;
```

`ViewConfiguration.java` (`8b948e548b78`) holds the numbers: `TAP_TIMEOUT = 100`,
`DOUBLE_TAP_TIMEOUT = 300`, `DOUBLE_TAP_MIN_TIME = 40`, `TOUCH_SLOP = 8`,
`DOUBLE_TAP_SLOP = 100`. `onTouchEvent()` handles `ACTION_CANCEL`.

Two things follow for this file.

- **The 500 ms window here is not evidence that fingers are slow.** 300 ms is the
  number when the interval is measured at the sample. Ours measures poll latency
  instead. Stamping the sample puts 300 ms back in play.
- **`DOUBLE_TAP_MIN_TIME = 40` is what open question 3 is asking for**, and it is
  a lower bound on the interval rather than a refractory period after a resolved
  gesture. A lower bound drops a bounce and keeps a fast third tap. The
  refractory window dropped both; it went in T-266 step 5.

### The web platform

W3C Pointer Events Level 3, section 4.2.7, "The pointercancel event": the user
agent MUST fire `pointercancel` when it detects a scenario to suppress a pointer
event stream. A standard event type whose only job is "this stream can no longer
be trusted, do not make a gesture of it". The `Cancel` edge below is that idea.

### Linux, on this exact chip

Mainline `drivers/input/touchscreen/goodix.c` (`torvalds/linux`, `5ed62a96e06b`)
is interrupt driven: `devm_request_threaded_irq()` with `IRQF_ONESHOT`, and
`goodix_ts_irq_handler()` reads the report then writes 0 back to the coord
register to clear it.

It gates on the same bit this firmware does -- `GOODIX_BUFFER_STATUS_READY`,
which is `BIT(7)`, our `status & 0x80` -- but there the bit is a **validity check
after an interrupt**, never the event itself. The comment in
`goodix_ts_read_input_report()` says why:

> The 'buffer status' bit, which indicates that the data is valid, is not set as
> soon as the interrupt is raised, but slightly after. This takes around 10 ms to
> happen, so we poll for 20 ms.

**The INT line is wired on our boards and nothing uses it.** SDK `BoardConfig.h`,
X4 Pro profile: *"CONFIRMED ON HARDWARE: INT=GPIO10, RST=GPIO4"*. The T5 S3 Pro
profile names `INT3`. The only `attachInterrupt` in the whole SDK is the EPD busy
line, in `FreeInkDisplay/src/bus/EpdBus.cpp`.

### Espressif, twice, and both are the three-layer shape

ESP-IDF `components/touch_element`, read from the pinned `5.5.2.260206` on disk.
An ISR pushes into `intr_msg_queue` with `xQueueSendFromISR`; a periodic
`esp_timer` turns that into Press / Release / LongPress; the app drains a second
queue, `event_msg_queue`. Two queues, and the recogniser never runs in the app's
loop.

`esp-iot-solution` `components/button/iot_button.c` (`69fbec42dcae`) is the usual
answer to double click on an ESP32. One `esp_timer` at
`CONFIG_BUTTON_PERIOD_TIME_MS` (default 5 ms) drives a state machine per button,
counted in ticks of that period rather than in `millis()`. Its `Kconfig`
defaults: debounce 2 ticks, short press 180 ms, long press 1500 ms.
`BUTTON_DOUBLE_CLICK` and `BUTTON_MULTIPLE_CLICK` are counted in `button_handler()`.

This one also answers the upstream question: a layer built the way Espressif's
own components are built is easier to argue in a `freeink-sdk` PR than something
invented here.

### LVGL, the one that also polls

LVGL polls and still keeps the timing. `lv_indev.c` (`lvgl/lvgl`, `991e067db3af`),
in `indev_read_core()`, lets the driver stamp its own sample and only falls back
to read time when it did not:

```c
/*Set the time stamp to the current time is it was not set in the read_cb*/
if(data->timestamp == 0) data->timestamp = lv_tick_get();
```

Long press is then `lv_tick_diff(i->timestamp, i->pr_timestamp)` -- against the
sample's stamp, not the current tick. Reading runs on its own `lv_timer` created
in `lv_indev_create()`, not on the app's frame loop. `LV_EVENT_PRESS_LOST` is its
cancel.

### Three rules all five share

1. The sampler and the recogniser run off the thread that draws.
2. Gesture timing is measured from when the sample was taken.
3. There is a way to say "do not make a gesture of this stream".

Our home key does the third and not the first two: it runs on the loop and
times the edges at the read ("One recogniser, 2026-12-14"). The proposed shape
below is a return to the ordinary one, not a rewrite for elegance.

### What is ours, and not borrowed

**Rejecting a frame read after a sampling gap, and emitting `Cancel` for a key
seen down before the gap and up after it, appears in none of the five.** None of
them needs it: their sampler never stalls. Ours stalls for seconds during a map
render. The rule stands on that ground alone, and it gets labelled as ours rather
than as prior art.

None of this section is measured on our hardware. It is five foreign sources
read.

## The proposed shape

**Not built as a whole.** For the home key, L2 exists in the app over the SDK's
edges, without L0/L1's sample stamps ("One recogniser, 2026-12-14"). Three
layers, one vocabulary, a spec per key.

- **L0, level sources.** GPIO/ADC, the expander button, the GT911 key bit, touch
  contact, and app-injected virtual keys. They report a level and a sample time
  and nothing else. No timers.
- **L1, edge layer, per key.** Owns `down` and `downAt` and emits
  `Down` / `Up` / `Cancel`. Two policies: a *continuous* level (GPIO, expander)
  keeps today's debounce; a *frame-latched* level (GT911) discards a frame read
  after a sampling gap and re-reads, and a key seen down before the gap and up
  after it emits **`Cancel`** — the release time is unknown, so neither a tap nor
  a hold may be claimed from it.
- **L2, one recogniser per key**, parameterised
  `{longMs, doubleWindowMs, repeatStartMs, repeatIntervalMs, minPressMs}`, emitting
  `Tap` / `DoubleTap` / `LongPress` / `Repeat`. The only permitted duration query
  is `heldMs(key)`, which is `now - downAt` while down and **0 otherwise**.

The frame-latched sources must be polled from a **task**, not from `loop()`, or
the edge timestamps keep measuring loop latency. The SDK already contains an
async poll task; this firmware never starts it (`grep beginAsync` finds no call
in our tree), and it queues too little to drive a recogniser as written.

`Cancel` over guessing is the deliberate trade: a genuine tap that straddles a
render is dropped and the rider taps again, which is cheaper than a phantom hold
or a mode toggled by a stale frame, each of which costs a 1–2 s refresh.

Split: L0/L1/L2 belong in **`freeink-sdk`**, which is our own fork
(`github.com/rfordinal/freeink-sdk`), so this is a fix at the source rather than
a workaround. The app keeps the key-to-meaning mapping, the hint-box hit test
(it needs the theme), and a facade over the legacy
`wasPressed`/`wasReleased`/`isPressed` so the ~96 existing call sites compile
unchanged.

## Failure inventory

Ranked by how likely it is to bite. Everything here is `[read]` from the code
unless marked otherwise.

1. **Any edge inside a blocking render is gone.** `gpio.update()` runs once per
   loop iteration; a press and release both inside the gap never happen as far as
   the firmware is concerned. On the GT911 the tap leaves a `count=0` frame, so no
   press edge ever existed.
2. **A missed home-key release has two more consequences** beyond the frontlight
   case: the second tap of a double tap expires into a Select, and the stale
   latched key turns the rider's *next screen touch* into a tap event seconds
   late. `[inferred]`
3. **Blocking sub-loops eat resolved gestures.** `CrossPointWebServerActivity`
   and `FontDownloadActivity` call `mappedInput.update()` themselves, and only
   `Back` is read. The home key's double tap and hold are counted since
   2026-12-14 and survive them; its Select still expires there.
4. **The power-saving cadence drops short presses.** After three idle seconds the
   loop delay becomes 50 ms while the debounce needs the same state in two
   samples; a tap shorter than one gap is never committed. `[inferred]`
5. **`getHeldTime()`** — the three problems above.
6. **The T5 S3 Pro user button cannot long-press Confirm at all.** Its hook emits
   a ~30 ms synthetic pulse *after* release, so `isPressed(Confirm) &&
   getHeldTime() >= X` is unreachable on that board — every reader feature built
   that way is dead there.
7. **Synthetic gestures answer both `wasPressed` and `wasReleased` in one frame**
   (the home-key Confirm and the left-edge Back swipe), so an activity that tests
   both acts twice. The Back swipe also still answers `wasSwipe() == Right`.
8. **`ButtonNavigator` swallows one release after a cancel.** It clears its
   continuous-run marker only on a release edge, and a cancelled hint-box press
   emits none.
9. **A GT911 NACK on the user button reads as a release** (`BoardT5S3.cpp`
   returns false on a failed read), so one bus glitch mid-hold is a spurious
   Select plus a restarted hold timer. `[read]`, frequency `[needs-measurement]`.
10. **Only touch point 1 is decoded**, so a second contact makes the reported
    point jump past the slop and a release can decode as a swipe. `[inferred]`

## The instrument: `CMD:TOUCHLOG`

`[read]` Built 2026-09-14 for step 1 of T-266. Every open question below is a
question about **when a byte changes**, and nothing in this firmware could see
that: what gets recorded today is the recogniser's opinion after the fact, and
that opinion is stamped when the loop got round to reading it.

`src/DebugTouchLog.h` has the reasoning; the shape in one place:

```
CMD:TOUCHLOG                     3000 ms at 5 ms, clearing after each ready frame
CMD:TOUCHLOG 6000 5000 noclear   6 s at 5 ms, never acknowledging a frame
```

Per sample it records `micros()` at the read, the status byte at `0x814E`
(bit 7 buffer-ready, bit 4 the capacitive home key, bits 3..0 the contact
count), and **the level on the GT911's INT line**, which mainline Linux treats
as the event and this firmware does not read at all. Output is run-length
encoded on the (status, INT) pair, so a state that holds shows as one line with
a repeat count rather than as 600 identical lines.

Three deliberate choices, each of which is the answer to a question the log
would otherwise beg:

- **The capture blocks `loop()` and never calls `gpio.update()`.** The failure
  only happens while the loop is blocked, so an instrument that keeps polling
  measures a state the bug does not live in.
- **`clear` versus `noclear` is open question 2 made runnable.** `clear` writes
  0 back to `0x814E` after every ready frame, the way `goodix_ts_irq_handler()`
  does; `noclear` never writes, so a frame left unacknowledged stays visible for
  as long as the controller holds it.
- **A failed read is recorded as `0xFF`, not dropped.** A silent gap in a log
  reads as a quiet controller, and telling those two apart is half the point.

This is the ordinary instrument rather than an invention: Linux has `evtest`,
Android has `getevent`, and both print raw timestamped events before any gesture
layer interprets them. Neither reaches here, because both sit above a driver we
do not have -- this is the same idea pushed down to the one register that driver
would read.

Devel builds only, gated on its own `ENABLE_TOUCHLOG_CMD`, set on `x4pro` and
`t5s3pro` (the two boards with a GT911) and on no release env. Serial only,
never on the BLE grammar: the reply says nothing about the rider, but a command
that freezes the screen for eight seconds is a denial of service for whoever
picks up a lost device, and BLE advertises with no pairing and no bonding.

### `CMD:LOOPGAP`, the other half

The capture says what the controller does; `CMD:LOOPGAP` says whether anyone is
listening. It records the interval between successive `gpio.update()` calls --
the sampler itself, hooked at the six call sites in `loop()` rather than in
`HalGPIO::update()`, because `lib/hal` cannot include `src/` and the simulator
replaces that directory wholesale. Kept as a histogram plus the ten worst gaps,
since the interesting number is the tail: a render is rare against thousands of
fast iterations.

**It resets on read**, so a render can be isolated -- read, do the thing, read
again.

A first attempt hooked `MappedInputManager::update()` and reported zero samples
forever: in this firmware only two activities call it, and `loop()` calls
`gpio.update()` directly.

**Two more blocks in the same reply, since 2026-12-12** (`src/DebugTouchLog.h`
has the why of each):

- `RENDERLOCK_WAIT` / `RENDERLOCK_WORST`: every loop-task `RenderLock` take over
  2 ms, the ten worst with the caller's address and `millis()`, so a wait can be
  lined up with the gap it made.
- `GAPTRACE`: a watcher task on the other core snapshots the loop task's saved
  stack 300, 700 and 1,100 ms into any gap and keeps up to twelve return
  addresses plus the task state. Blocked or ready means the addresses are where
  it is; running means it is computing and the saved frame is stale, so none are
  kept. Eight samples per read, the rest counted in `dropped=`. Xtensa only.

Decode either with the **flashed build's own ELF**:
`xtensa-esp32s3-elf-addr2line -pfC -e firmware.elf <pc-1>`. A trace names the
waiting call to the line, which reading the loop could not: that is how
"Where the loop waits, 2026-12-12" was found in one bench run.

**Send nothing the screen will not eat.** `pos` and `info` are map-console words.
Off the map nothing consumes them, and `main.cpp`'s stuck-head drain (the block
just before the `CMD:` reader) removes one byte at a time, each after its own
five-second wait, so a few dozen stray lines block every `CMD:` for tens of
minutes. It cost two board resets on 2026-12-12: once when a T5 S3 Pro's first
`confirm` stopped on the satellite screen, once when a stray glass tap opened the
map menu mid-bench.

**Read the reply whole, and only once.** `CMD:LOOPGAP` resets its window as it
answers, so a reader that drops lines destroys the evidence. `tools/mapcmd.py`
(parent repo) prints only the `NAME:` header lines and loses the histogram, the
worst list and the `GAPTRACE` entries; it cost a T5 S3 Pro run with two traced
gaps on 2026-12-14. Use `loopgap_bench.py`, which prints the block between
`LOOPGAP_BEGIN` and `LOOPGAP_END`.

### `delay<N>`, and why the capture arms itself

A third mode, added for open question 5: never acknowledge, until the frame has
sat unacknowledged for N ms, then acknowledge **exactly once and never again**.
What follows that single write is the whole measurement, so clearing a second
time would destroy it. `TOUCHLOG_CLEARED:<us>` marks the instant.

**And the capture waits for the finger, not the other way round.** The first
three attempts came back empty because the operator was being asked to tap inside
a window opened by a chat round trip, and that round trip is unpredictable -- 
sometimes tens of seconds. Being told to time a 5 ms-resolution experiment by
hand is not an instruction, it is a design defect. So a delay-mode capture arms
first: it reads without clearing and without recording until a frame appears, up
to 20 s, and only then starts the window and the delay clock. `TOUCHLOG_ARMED`
reports how long it waited and whether it timed out, so an empty capture can
never be mistaken for a quiet controller.

The arm phase polls with `delay(2)` rather than the recording loop's busy-wait:
20 s of spinning would starve the idle task and trip the watchdog, and cadence
does not matter while nothing is being recorded. The wait is also, conveniently,
the exact state under study -- a register left unacknowledged while nobody polls.

Both commands are gated on the same `ENABLE_TOUCHLOG_CMD`.

**Results are in "What the controller and the loop actually do".**

## Open, with the measurement that settles each

**Four of the six are answered.** Question 5 was opened and closed the same
day: it existed because the mechanism above rested on an assumption, and the
assumption turned out to be right. 2026-09-14, X4 Pro, `CMD:TOUCHLOG` and
`CMD:LOOPGAP`; the numbers are in "What the controller and the loop actually do".

1. ~~Does the GT911 raise the buffer-ready flag periodically while a finger sits
   motionless, or only on change?~~ **Answered, and it is both.** A held
   *contact* produces a frame every 10 ms; a held *key* produces none at all.
   The SDK comment was right about the key and wrong about the glass, and the L1
   policy has to treat them as two sources rather than one.
2. ~~Does an uncleared frame hold or get overwritten on this panel?~~
   **Answered: it holds, and it blocks.** One frame sat in `0x814E` for 7.99 s
   while the key was tapped repeatedly and nothing else got through. A straddling
   tap does not appear as a stale down and does not vanish -- it becomes the
   *only* thing the controller will report until someone clears the register.
   This kills the drain-it-later workaround outright.
3. ~~Are the extra tap events bounce or stale frames?~~ **Answered as far as the
   key is concerned: neither.** A press is exactly one frame and a release is
   exactly three, every time, on the glass and on the key alike -- that burst is
   what this controller does, not contact bounce, so `minPressMs` buys nothing
   here. The 2026-09-05 "three gestures from one double tap" is explained by the
   latch plus the stale `touchHomeKeyDown`, with no bounce needed.
4. **Who holds the T5 S3 Pro's I2C mutex during a panel refresh?** Still open,
   and still decides whether a poll task is enough or the read has to be
   interrupt-driven. What is no longer open is whether the interrupt is
   available: the INT line is in the board profile on both boards, confirmed on
   hardware for the X4 Pro (`BoardConfig.h`, *"CONFIRMED ON HARDWARE: INT=GPIO10,
   RST=GPIO4"*), nothing in the SDK attaches to it, and every frame with bit 7
   set was seen with it asserted -- 384 for 384 across the two complete
   captures, no exceptions.
5. ~~Does the controller re-report after a late acknowledgment?~~ **Answered
   the same day it was opened: yes, within one frame period.** `cap12`, the
   `delay2000` capture -- a key-press frame held 2.01 s, acknowledged once, and a
   fresh `0x80` 10 ms later. So a render-straddling gesture reaches the firmware
   as one tap, unless the poll after the resume is itself more than 700 ms away,
   in which case the hold timer fires first.
6. **The natural double-tap interval on this key**, with true timestamps. Partly
   filled in: free tapping gave key-press intervals of 885, 980, 595, 570, 240
   and 385 ms, and press-to-release is 60-90 ms over seven presses. A *deliberate* double tap has
   still not been captured, and that is the number the window should be set from.

## Considered and rejected: a double tap on the glass

**Decided 2026-09-14.** Written down because it is cheap to propose and expensive
to re-cost, and the next person to want it should start from the number rather
than from the idea.

A double tap on the glass cannot exist unless **every single tap waits** to find
out whether a second one is coming. Otherwise the first tap of a double tap also
fires as a single tap. That is the same trade the T5 S3 Pro's home key already
pays, and this file says so under "Whether the capacitive home key carries a
double tap" -- but on the glass it is not one key, it is the whole screen.

The cost, counted: **29 call sites** consume `wasScreenTapped()` or
`wasScreenTouchDown()` across the activities, and the **hint boxes** go through
`gpio.wasTouchTap()` in `MappedInputManager::pumpHintTouch()`. The hint boxes
stand in for hardware buttons, so making them wait would put a delay on what the
rider reads as a physical key. At Android's 300 ms that is 300 ms added to every
tap on the device.

Not worth it for a gesture nothing currently needs.

**What stays true anyway.** The recogniser is parameterised
`{longMs, doubleWindowMs, minInterTapMs}` and `doubleWindowMs = 0` means "fire
the tap on release, immediately", which is what the glass gets and what boards
without a key double tap already need. So the capability is one parameter away.
If a real use ever turns up, the work is not implementing it -- it is deciding
where the latency is acceptable, and that decision is the whole cost.

**What upstream thinks is unknown.** Neither `freeink-sdk` nor CrossPoint
implements a glass double tap. The latency argument above is ours, measured
against our own call sites; **no statement from either project has been read
saying they considered it**. Do not repeat this section as "upstream rejected it".

## Load-bearing behaviour a redesign must not break

- The ADC-ladder debounce, and the boot-time trick that absorbs a held button as
  a non-edge, which depends on it.
- `getPowerButtonHeldTime()` and `verifyPowerButtonWakeup()` — a per-key hold that
  already works the way the design generalises.
- The Confirm/Back and Confirm/Power hold styles for other boards.
- Tap position is the **first** contact sample, not the last.
- A hold suppresses the tap, on both the home key and the user button.
- The frontlight fires at the hold threshold while the key is still down — the
  light comes on under the thumb, which is the feedback that says "let go".
- Hint boxes: box index is the hardware button index, an empty label is not a
  button, the hit test runs in portrait, and sliding off fires nothing.
