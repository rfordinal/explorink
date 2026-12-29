# Observation mode: panning without losing the fix

The map screen's CONFIRM menu can switch the four direction buttons from the
zoom/marker ladders to a pan. Feature added and verified on hardware
2026-08-08. This file documents the state model, the pan math, a button race
found (and fixed) while testing it that affects every row in the menu, not
just this one, and two findings from getting the button hints' arrow glyphs
right, also verified on hardware the same day.

## What it is

`MapActivity::MapScreenMode` (`MapActivity.h:334`) is `Follow` or `Observe`.
Follow is the normal ride/hike/cycle screen (`MapActivity.h:52-58`'s button
table). Observe re-reads the same four buttons as a direction pad
(`MapActivity::handleButtons()`, `MapActivity.cpp:1264`): each press pans the
viewport 30 % of a screen the way it points, via `panBy()`
(`MapActivity.cpp:1394`). Button hints switch to `<`/`>` (front) and `^`/`v`
(side) -- plain literals, not `tr()`, same reasoning as the zoom ladder's
`+`/`--` (`MapActivity.cpp`, `drawZoomSideHints()`'s comment): a direction pad
reads as arrows, not words.

`MapScreenMode` is independent of `MapRideMode` (ride/hike/cycle,
`MapRideMode.h`): one picks what the frame is *for*, the other picks what the
buttons *do*. A rider can look around in any ride mode.

Entered and left from the CONFIRM menu (`MapActivity::openMapMenu()`,
`MapActivity.cpp:1314`) via a row that toggles, `toggleObserveMode()`
(`MapActivity.cpp:1362`). The row is hidden until a fix has actually drawn a
frame (`hasReceivedAny_`) -- same "no row that cannot do anything" rule the
Whole-route row already uses.

## The pan itself: a 30 % step through the current projection

`panBy()` does not track a separate "where am I looking" coordinate. It reads
the projection the frame *on screen* was drawn with (`proj_`, whether that
frame came from a real fix or the previous pan step), inverse-projects the
screen point `MapViewport::kPanStepPercent` of a screen away from the anchor
(`MapProjection::screenToMerc()`), converts back to lat/lon
(`MapProjection::mercToLonLat()`), and calls `renderViewport()` with that as
the new anchor -- the exact same function a ladder step or a real fix uses. A
pan is, mechanically, a viewport reset around a synthetic coordinate instead
of a GPS one.

**Not coalesced** the way `stepZoom()`/`stepMarker()` are (`armRedraw()`'s
settle timer). A pan step's target depends on the frame the *previous* step
drew, which does not exist until that render actually runs -- and `loop()`
cannot poll another button press until the blocking render returns anyway
(single-threaded, no async input polling on this path -- see the race below).
Coalescing would either collapse a burst onto the same target or need its own
accumulator, for no real benefit.

## Two coordinates, not one

`lastLatE7_`/`lastLonE7_`/`lastHeading_` (`MapActivity.h`) are "the fix a
ladder step re-renders around" -- and `panBy()` repoints them at the pan
target on every step, same contract, because `renderViewport()` always writes
its own arguments there.

That is wrong for one question: where is the rider *actually*, so "Follow
mode" can render around them instead of wherever panning left off. That
answer lives in its own fields, `observeReturnLatE7_` /
`observeReturnLonE7_` / `observeReturnHeading_` / `observeReturnSeq_`
(`MapActivity.h:381` area) -- set once on entry from whatever
`lastLatE7_` etc. held at that moment, and kept current by `applyFix()`
while Observe is active (`MapActivity.cpp:1673`), which records an
incoming fix there instead of redrawing -- same idea as `overviewShown_`'s
early return, just with its own return coordinate. `toggleObserveMode()`
renders around `observeReturnLatE7_` etc. when leaving Observe.

The same "no fix reaches the screen while observing" fact is also why
`MapActivity::loop()` stops BLE advertising (and drops any connection) while
Observe is active and no transfer is moving bytes -- `ble-advertising.md`,
"Observe mode: no radio when there is nothing to send or receive". A place the name
search went to keeps it up until its map came (`place-search.md`).

The live position marker is not drawn on the pan anchor while observing
(`renderViewport()`'s `if (screenMode_ != MapScreenMode::Observe)` guard
around `drawPositionMarker()`): the anchor is a pan target the rider chose to
look at, not a GPS fix, and a marker glyph on it would claim otherwise.

**Changed 2026-08-21, verified on hardware (maintainer, same day):** the
rider's real last fix (`observeReturnLatE7_`/`Lon_`) is now separately
projected into whatever the rider panned to and drawn there in the
sleep-marker style -- `MapActivity::drawObserveFixMarker()`, called from the
`else` branch of the same guard (`MapActivity.cpp`, `renderViewport()`).
Before this, Observe drew no marker at all, which read as "the fix was lost"
rather than "you are looking somewhere else". Same shape and same reasoning
as `drawSleepMarker()`'s ring-and-dot (`MapMarkerMetrics.h`'s
`kSleepMarker*`): no heading, because a stale heading dressed as current
would be exactly the kind of claim this mode already avoids for the anchor.
Skips silently, same as today, when the fix projects off the current
viewport -- no off-screen arrow, that would be a separate feature.

## The pan target is not the rider, and persistence had that wrong

**Found on hardware 2026-08-21 by the maintainer, through Nearby's `View on
map`.** The reported symptom: "it moved my position marker onto the water
source", at a place the rider was not.

The chain, and none of the three links is wrong on its own:

1. `renderViewport()` repoints `lastLatE7_`/`lastLonE7_` at whatever it draws
   (`MapActivity.cpp`, `renderViewport()`). That is deliberate and load-bearing:
   a zoom step re-anchors around the same place instead of jumping back to the
   rider.
2. So after a pan, a pin's `Show`, or Nearby's `View on map`, those two variables
   hold **the place being looked at**, not the fix. The code already knew this --
   it is why `riderLatE7()`/`riderLonE7()` exist and why `observeReturnLatE7_` is
   a separate field.
3. The ladder/fix save wrote `SETTINGS.mapLastLatE7 = lastLatE7_`. Which is the
   pan target.

The effect only shows up later, which is why it survived: the next entry into the
map bootstraps from the persisted value with `screenMode_ = Follow`, and Follow
draws the full position marker -- ring plus heading arrow -- at the anchor. So
the device claims the rider is standing wherever they last looked.

Fixed by persisting `riderLatE7()`, `riderLonE7()` and `riderHeading()`. In
Observe those return `observeReturn*`, which *is* the rider's last real fix,
kept up to date by `applyFix()`'s Observe branch. In Follow they are the same
variables as before, so nothing changes for the normal case.

**Pre-existing, and not a Nearby bug.** Panning away in Observe and leaving the
map does it, and so does a pin's `Show`; Nearby only made it easy to reach,
because `View on map` re-anchors on something that can be kilometres away.

Open: whether the ring-and-dot fix marker is distinct enough at a glance from a
POI square. If the rider's real fix is off the current viewport it is drawn
nowhere at all (deliberate, above), and that is the case a rider is most likely
to misread as "I am at the thing I looked at".

## Zoom while observing: a hold, plus two menu rows

Added and **flashed and verified on the panel 2026-08-17.** Serial log
of that pass: four holds produced `observe: hold zoom in` / `... zoom out`
followed by the matching `zoom step` line, with no `pan: half-screen step`
between them -- the release ending a hold did not pan. Both menu rows stepped
the ladder too (`zoom step` with no `observe:` line before it). 600 ms felt
right to the maintainer in that sitting: one person, one session, no misfires
seen. Not a measurement of the threshold -- what would settle it is a gloved
hand on a moving bike, which is where an accidental zoom would show up.

Observe took all four direction buttons for the pan, which left the zoom
ladder unreachable while looking around -- and the map screen has no spare
button (`MapActivity.h`, "There is no spare button"). The ladder comes back on
a **hold of the same two buttons that carry it in Follow**: Up held past
`kObserveZoomHoldMs` (600 ms, `MapActivity.cpp:72`) steps one rung in, Down one
rung out (`handleButtons()`, `MapActivity.cpp:1953` onward).

Three consequences, all deliberate:

- **A pan fires on button release in Observe, not on press.** A press cannot
  be told from the start of a hold until it ends. All four buttons moved to
  release together -- half a direction pad answering on press and the other
  half on release is a difference the hand feels.
- **One rung per hold, no repeat.** The step arms a redraw that blocks
  `loop()` for the better part of two seconds, so a repeat rate would be
  fiction, and the ladder is seven rungs wide
  (`MapViewport::kZoomStepCount`, 1..45 m/px).
- **The release that ends a hold-zoom does not also pan.**
  `observeHoldZoomed_` (`MapActivity.h:496`) latches that, cleared by the
  Up/Down release it belongs to, and defensively cleared when neither button
  is down and no release is pending (`MapActivity.cpp:1987`, `:1995`).

The rung change re-anchors on `lastLatE7_`/`lastLonE7_` through
`renderCurrent()` -- which `panBy()` has been repointing at the pan target all
along (see "Two coordinates, not one" above). So zooming keeps what the rider
panned to and does not snap back to the fix. Same anchor point the pan itself
measures from (`MapViewport::kAnchorScreenX`, `markerYForStep()`), so pan and
zoom agree about which pixel stays still.

A hold is invisible on a still panel. So the CONFIRM menu carries **Zoom in**
and **Zoom out** rows while Observe is active (`openMapMenu()`,
`MapActivity.cpp:2159` area, `STR_MAP_ZOOM_IN` / `STR_MAP_ZOOM_OUT`) -- that is
where a rider who never guesses the hold finds the ladder. Each row is hidden
at its end of the ladder rather than shown doing nothing, the same "no row that
cannot do anything" rule the Whole-route and Observation-mode rows follow. The
rows render immediately instead of waiting out `stepZoom()`'s settle timer: a
menu row cannot be pressed in a burst, and the popup's pixels need a frame
anyway.

Follow mode gets no such rows. There the two side buttons *are* the ladder.

**Open, needs hardware:** whether 600 ms is right. Too short and a deliberate
pan zooms by accident; too long and the hold feels dead. Nothing about
pan-on-release has been felt on the device either -- that is the other thing
the first ride will answer.

## Finding: CONFIRM's press/release race reopened the menu after every Select

**Verified on hardware, 2026-08-08.** Picking any row from the map menu
(Refresh, Mode, Observation mode, Whole route) closed the popup, ran the row's
action -- and then the menu reappeared, as if the row had done nothing. First
seen testing Observation mode, but the mechanism has nothing to do with that
row specifically; it is the menu's own button wiring, and would have hit
Refresh and Whole-route identically.

**Mechanism:**

- `OptionPopup` selects a row on CONFIRM's *press* edge
  (`components/OptionPopup.h:97-101`).
- `MapActivity::handleButtons()` opens the menu on CONFIRM's *release* edge
  (`MapActivity.cpp:1300`, pre-fix).
- Button state only updates once per outer Arduino `loop()`, in
  `gpio.update()` (`main.cpp:520`) -- called *before* the current activity's
  own `loop()` runs, not during it.
- Every row's action renders the map (`renderViewport()`), which blocks for
  the better part of two seconds (`MapActivity.h:59-63`'s badge comment).
  Nothing polls the GPIOs during that block.
- A human's press-release cycle is far shorter than that render. By the time
  it returns and the *next* outer `loop()` calls `gpio.update()`, the
  physical button reads as released while the last polled state was
  "pressed" -- a fresh `wasReleased(Confirm)` edge, fired for the first time
  on this next poll, no matter how long the render took.
- The popup is already closed by then (the Select set `active = false`), so
  `MapActivity::loop()`'s popup-input branch is skipped and `handleButtons()`
  runs -- sees that release, and calls `openMapMenu()` again.

**Fix:** the exact pattern already used for Back's identical problem
(`suppressBackRelease_`, same file). `suppressConfirmRelease_`
(`MapActivity.h:541`) is set in `loop()` when the popup was active and
consumed a CONFIRM *press* (`MapActivity.cpp:1140`), and cleared the one time
`handleButtons()`'s CONFIRM-release check would otherwise reopen the menu
(`MapActivity.cpp:1306-1308`).

Unlike Back's case, no extra redraw is needed alongside the suppress: Back's
press-driven close has no action of its own, so nothing else repaints the map
underneath it. Every Select branch already renders as part of doing its job.

Not a new problem class: `EpubReaderActivity` already has the identical guard
under a different name, `ignoreNextConfirmRelease`
(`EpubReaderActivity.h:48`, set at `EpubReaderActivity.cpp:532,542,550` after
a bookmark add or KOReader sync launch that renders synchronously off a
Confirm press). `MapActivity`'s menu just did not have its own copy of that
guard. **Open:** whether any *other* `OptionPopup`/list-select consumer with
a release-edge open and a synchronous-render Select is still missing this --
worth grepping for (`wasReleased(...Confirm)` next to an `OptionPopup` in the
same file) rather than assuming `EpubReaderActivity` and `MapActivity` are
the only two.

## Finding: no builtin font has arrow glyphs except OpenDyslexic, and only its Bold cut is thick enough

**Verified on hardware, 2026-08-08.** `<`/`>`/`^`/`v` (the first cut of the
Observe-mode hints) read fine but looked like an afterthought; real Unicode
arrows (U+2190-U+2193) were the ask.

`fontconvert.py`'s default codepoint list already includes the Arrows block
(`(0x2190, 0x21FF)`, `lib/EpdFont/scripts/fontconvert.py`'s `intervals`), but
that only matters if a source face actually has the glyphs -- the tool skips
anything `face.get_char_index(cp)` returns 0 for
(`fontconvert.py:403-405`). Checked every builtin source face
(`lib/EpdFont/builtinFonts/source/*/`) with `fontTools`: Ubuntu, NotoSans,
NotoSansHebrew, NotoSansArabic, Ubuntu-Vietnamese and NotoSerif all answer
`False` for U+2190-U+2193. **OpenDyslexic is the only one that has them**,
already in the repo for the reader's accessibility font option
(`lib/EpdFont/builtinFonts/source/OpenDyslexic/`).

Regenerated `ubuntu_10_regular.h`/`ubuntu_10_bold.h` with
`OpenDyslexic-Bold.otf` appended to the fontstack (lowest priority, same
"borrow a glyph from a fallback face" pattern the Hebrew/Arabic/Vietnamese
supplements already use) and `--additional-intervals 0x2190,0x2193` --
`lib/EpdFont/scripts/convert-builtin-fonts.sh` doesn't have this font pinned
to a variable, so it was a one-off invocation, not a change to that script.
`OpenDyslexic-Regular`'s cut of the same four glyphs exists too but reads
thin at 10 px; `-Bold`'s is visibly heavier side by side
(`PIL`-rendered comparison, not just read-off-the-code) and was used
instead, on both the regular and bold variants of `ubuntu_10` -- the glyph
data for U+2190-U+2193 is identical in both, since neither Ubuntu face
supplies it.

`notosans_8_regular.h` got the same treatment in an earlier pass, then the
side hints moved to `UI_10_FONT_ID` anyway (see below) -- reverted rather
than shipped unused.

## Finding: default arguments do not virtualize, so per-theme font choice can't be a default value

**Verified on hardware, 2026-08-08, the hard way.** Both `drawButtonHints()`
and `drawSideButtonHints()` (`BaseTheme.h`) needed a per-caller font
override, so MapActivity's Observe-mode hints could ask for a bigger font
than whatever a screen's theme normally draws hints in. The obvious approach
-- give the parameter a default value, a different one in each theme's own
override -- shipped, built clean, and then grew the button-hint text on
every other screen in the firmware, not just the map.

Cause: `GUI` (`components/UITheme.h:50`) is
`UITheme::getInstance().getTheme()`, typed `const BaseTheme&`
(`UITheme.h:22`) -- a fixed static type, regardless of which concrete theme
(`LyraTheme`, `RoundedRaffTheme`, `BaseTheme` itself) is actually selected at
runtime. A default argument is resolved against the **static type at the
call site**, not the override that ends up running. Every existing
`GUI.drawButtonHints(...)` call in the codebase omits the new parameter, so
every one of them got `BaseTheme`'s declared default (`UI_10_FONT_ID`) baked
in at compile time -- then virtual dispatch correctly ran `LyraTheme`'s (or
`RoundedRaffTheme`'s) actual body, with that wrong value, silently replacing
the `SMALL_FONT_ID` those bodies used to hardcode. `LyraTheme`'s and
`RoundedRaffTheme`'s own declared defaults were never reachable through
`GUI` at all -- dead code from the moment they were written.

Fix: a sentinel, not a default. `fontId = 0` at every layer (0 is already
reserved as fontIds.h's "not found" value, `fontIds.h:15`, never a real
font ID); each override checks `if (fontId == 0) fontId = <its own font>;`
in the function body, where virtual dispatch has already picked the right
one. Same fix applied to `btn3FontId`/`btn4FontId`, the follow-up parameters
that let Exit/Select stay at each theme's normal size while only the arrow
slots (btn3/btn4) pick up the bigger font -- a single shared `fontId` for
all four positions was the first attempt, and grew Exit/Select too.

**General, not map-specific**: any virtual method on `BaseTheme` (or any
base class dispatched through a base-typed reference) that wants a
per-override default value has this exposure. A default argument can only
safely vary by override if every override's caller reaches it through that
override's own static type -- never true for anything called via `GUI`.

## Finding: the zoom side hints never checked the ladder ends, and were weaker than the pan hints

**Verified on hardware (X4 Pro), 2026-09-19.** `drawZoomSideHints()` drew
`"+"`/`"--"` at `SMALL_FONT_ID` (this file's default), unconditionally --
unlike the pan hints just above, it had no bounds check at all. Three
rider-visible gaps, all against a box that stays plausible-looking while
lying:

- **Weak glyphs, two ways.** `SMALL_FONT_ID` has no bold face (`main.cpp`'s
  single-glyph constructor) and is two points smaller than the pan hints'
  `UI_10_FONT_ID` -- the doubled `"--"` (this file's own note above, and
  `MapActivity.cpp`'s `drawZoomSideHints()` comment) was already compensating
  for a thin hyphen at that size. Switching the font to `UI_10_FONT_ID` alone
  was not enough: `drawTextRotated90CW()`'s `style` parameter defaults to
  `EpdFontFamily::REGULAR` and no caller of `drawSideButtonHints()` had ever
  passed anything else, pan hints included -- harmless for the arrows, whose
  U+2190-U+2193 glyph data is identical in both cuts of `ubuntu_10` (neither
  Ubuntu face supplies them; both cuts borrow the same bitmap from
  `OpenDyslexic-Bold`, this file's finding above), but `+`/`-` really do
  differ between `ubuntu_10`'s regular and bold cuts. `drawSideButtonHints()`
  gained a `bold` parameter (a plain `bool`, not `EpdFontFamily::Style` --
  `BaseTheme.h` only forward-declares `GfxRenderer` and has no reason to pull
  in that type), and `MapActivity::drawZoomSideHints()` is the one caller
  that passes `true`.
- **No hard stop.** `stepZoom()` (`MapActivity.cpp`) already refuses past
  `zoomStep() == 0` or `zoomStep() + 1 == MapViewport::kZoomStepCount`, and
  `openMapMenu()`'s Zoom In/Out rows already hide at those exact bounds
  (this file's "Zoom while observing" section) -- the side-hint box was the
  one place on the same screen that still let a rider press a button that
  does nothing.

**First fix attempt was wrong and was caught by the maintainer watching the
live device, not by review.** The first cut dimmed the disabled box with
`BaseTheme::dimDisabledRow()` (the every-2nd-row line screen `OptionPopup`
uses for a disabled list row) drawn *over* the box's own border -- on glass
this read as the border partially vanishing, not as a button, because a
1-2 px rounded-rect outline and a 2 px line screen collide directly. The
actual established convention for "this control still exists here but can't
fire right now", already shipping on the *same screen* for the front hint
band, is `LyraTheme::drawButtonHints()`'s SMALL-sized button (`LyraTheme.cpp`,
`smallButtonHeight = HintGeometry::scaleMetricY(15)` vs the active
`buttonHeight` of 40): an empty front label shrinks that box to a stub
anchored at the bottom edge rather than removing it or dimming it. Side
hints had never needed this before, so no equivalent existed there --
`dimDisabledRow()` was a plausible-sounding but invented substitute, not a
reuse of anything already on screen.

Fixed for real by giving the side-hint box the same treatment, along its own
anchor edge: `LyraTheme::drawSideButtonHints()` shrinks a `topDisabled`/
`bottomDisabled` box to `kSideBoxSmallWidth` (11 px, the same 15/40 ratio
`drawButtonHints()` uses, applied to `sideButtonHintsWidth`'s 30 instead of
`buttonHintsHeight`'s 40) while keeping the edge it's anchored to flush --
the screen's right edge on X4 (`x + width` constant), the left/right screen
edges on X3 -- exactly mirroring how the front box keeps its bottom edge
flush while its top edge sinks. No text, no fill difference otherwise. `Base`
theme (Classic) has no such stub in its own front hints either, so its
`drawSideButtonHints()` just treats `topDisabled`/`bottomDisabled` as an
empty label -- consistent with itself, not a second convention.
`topDisabled`/`bottomDisabled` take priority over a non-empty label at each
call site (`MapActivity` always passes `"+"`/`"--"` literally and lets the
flag decide the box's shape, the same division of responsibility `fontId`
already has between caller and theme).

**Does not re-trip the default-argument trap two sections above.** All three
new parameters (`topDisabled`, `bottomDisabled`, `bold`) default to `false`
in `BaseTheme.h` *and* in `LyraTheme.h`'s override -- unlike `fontId`, where
`BaseTheme`'s and `LyraTheme`'s declared defaults actually disagreed, every
existing `GUI.drawSideButtonHints(...)` call that omits these arguments
(`OptionPopup.h`, `KeyboardEntryActivity.cpp`, `drawPanSideHints()`) resolves
the omitted value against `BaseTheme`'s static type and gets `false` baked in
at compile time -- which is also what every override's own default would
have produced, so there is no value to diverge from. Safe only because the
values happen to agree everywhere; a future default that must differ per
theme needs the `fontId = 0` sentinel pattern instead, not a plain default.

## Finding: the X3 side-hint boxes were transparent -- the X4 fix for the same bug never reached the X3 branch

**Verified on hardware (X3), 2026-10-18.** `57157ce8` (2026-08-06) backed the
X4 branch of `drawSideButtonHints()` with a white fill before the outline, in
both `BaseTheme.cpp` and `LyraTheme.cpp` -- `drawRect`/`drawRoundedRect` only
stroke a border, so without a fill first, whatever the map already drew at
that spot shows straight through the box. The commit's own message said "both
themes", meaning `BaseTheme` and `LyraTheme`; it did not mean both device
layouts. Each file's `gpio.deviceIsX3()` branch was left exactly as it was
before the fix -- outline and text only -- so the X3 side-hint boxes kept
showing map ink through them, for over two months, on the one board the
original report never ran on.

Fixed by adding the matching `fillRect(..., false)` (`BaseTheme.cpp:315-345`)
and `fillRoundedRect(..., Color::White)` (`LyraTheme.cpp:468-510`) calls
ahead of each existing outline call, inside the `gpio.deviceIsX3()` branch,
sized to that branch's own one-box-per-side geometry (not copied from the
X4 branch's stacked two-box footprint, which does not apply to X3's layout).

**Caught by the maintainer looking at the device, not by review or a host
test** -- there is no host-side rendering check that would catch a missing
fill call, because the bug produces a syntactically ordinary draw sequence
that merely omits one call. Confirmed fixed with
`tools/device_map_shot.py --width 792 --height 528`: the Follow-mode `+`/`--`
boxes sit on an opaque white tag with no map lines showing through, at
`kSideHintX3Y = 155` (landscape).

**A verification trap while chasing this**: the first screenshot attempt
showed neither hints nor the header -- not a transparency bug, a mid-render
capture. The console's `zoom` command had just loaded a dense tile area
(16,595 ways, 1.42 MB read), and `device_map_shot.py`'s 4 s `SETTLE_S` is not
long enough for every area -- `composeViewport()` draws the header and
`drawMapButtonHints()` only after the layer pass finishes, so a screenshot
taken too early catches tiles with no chrome at all, which looks like chrome
is missing rather than like a slow frame. Re-grabbing the same frame a few
seconds later (no new `zoom` command, so no new render) showed the finished
frame with both boxes present and opaque.

## Finding: zoom side hints moved from text to icons, and the first icon rotation guess was wrong

**Maintainer's call, 2026-10-18.** `drawZoomSideHints()`'s plain-text `"+"`/
`"--"` read too faint on the X3 to be sure which box did what -- the doubled
hyphen (this file's earlier finding, above) was already a workaround for a
legibility problem, not a design choice. Replaced with Lucide `plus`/`minus`
icons, rasterized bold (`scripts/gen_side_hint_icons.py`, stroke-width bumped
from Lucide's default 2 to 3.2) into `src/components/icons/side_hint_icons.h`.
`drawSideButtonHints()` (`BaseTheme.cpp`, `LyraTheme.cpp`) gained optional
`topIcon`/`bottomIcon` parameters: when set, the box's fill/border/
disabled-stub logic is unchanged and only the content step swaps from rotated
text to a plain icon draw.

**First cut used `GfxRenderer::drawIcon()`, and that was wrong -- caught on
hardware, 2026-10-20.** The reasoning seemed solid: this box's TEXT already
goes through `drawTextRotated90CW()` because the box sits sideways on the
screen edge, so an icon should go through the matching rotation
(`drawIcon()`'s baked-in quarter turn) to read right-side-up the same way.
Flashed it, screenshotted the Follow screen: the plus looked fine (a plus is
rotation-symmetric, so the mistake was invisible there), but the minus came
out as a **vertical bar**, not horizontal.

The reasoning's flaw: `drawTextRotated90CW()`'s rotation is not a convention
this box's content is supposed to read correctly through -- it is *why* the
plain-text `-` was already thin and `--` had to be doubled. Rotating a
horizontal stroke into a box like this one turns it into a near-vertical
sliver; that is the bug drawMono1bpp/drawIcon's existing doc comments already
warn about for the map's *other* icons (`MapActivity.cpp:2239`, `:2457`), and
it applies here too even though the bug was first noticed as "the text is
thin" rather than "the icon is rotated". The box's own border is drawn in
plain, unrotated coordinates and always read correctly; an icon drawn with
`drawMono1bpp()` (no extra rotation -- the ordinary map-screen convention)
reads correctly for the same reason, and was the fix.

**Lesson for the next sideways-box icon**: this box's established "the text
goes through a special rotation" is local plumbing for how fonts render
glyphs upright at this position, not a reusable orientation contract. A new
element in the same box should default to the *unrotated* coordinate frame
(same as the box's own border) and only add a transform if a screenshot shows
it is actually needed -- not because a neighboring text call happens to use
one, for an unrelated reason.
