# Missing tile tracking

`MissingTilesStore` (`src/MissingTilesStore.h`, `src/MissingTilesStore.cpp`)
records which map tiles the device tried to open and could not, across
restarts, with a hit count per tile. The device never fetches a tile itself --
this is a record of what a real ride actually needed, so whoever builds tiles
can prioritise (`docs/roadmap.md`, "Public tile CDN"). The list is readable
over the map console (`missing`, below), which is what lets a phone ask the
device what it is short of and push those tiles back
(`docs/ble-map-transfer-protocol.md`).

> **Optimisation review, 2026-08-06.**
> [`optimization/04-tile-sync.md`](optimization/04-tile-sync.md) reviews this
> store and the `TileSyncActivity` that consumes it. One open item is still
> open: completion counts landed *files* rather than settled rows, so a sync can
> declare itself done with rows still waiting.
>
> The other -- arrivals on the map screen clearing nothing, a regression from
> `412e0ed9` -- was fixed on 2026-08-07 by
> `MapActivity::drainTransferredTiles()`, which the autosync work below needed
> anyway. Read off the code, not yet run against a real arrival.

## Autosync needs the phone link, so a GNSS session has none

**Since 2026-09-03 the map runs one radio, not two.** With `mapGnssPosition` on,
`MapActivity::onEnter()` never calls `BlePositionServer::begin()`, so nothing on
the map screen can ask the phone for a tile: a missing tile stays hatched for the
whole session. The tile sync screen is unaffected and still fetches over BLE.

Why it is a trade rather than a bug, and what else it costs:
[`map-header-status.md`](map-header-status.md), "One radio per session, so one
set of icons".

## A tile that is out of date is a different list

This store is about tiles the device **does not have**. A tile that opens fine
and draws fine but has been republished since is a different question with a
different answer, and it is **deliberately not recorded here**. Two properties
of this store make it the wrong home:

- Its records persist, so a stale entry would survive the fetch that fixed it
  and the device would come back up asking for a tile it already holds.
- It evicts by hit count, so a burst of stale entries would be dropped first --
  or, in the live check, would push out genuinely missing tiles.

`StaleTilesList` (`src/activities/map/StaleTilesList.h`) keeps those in memory
instead, empty on every boot. See [`tile-freshness.md`](tile-freshness.md) for
the signal, the setting and the loop guard.

## A fully hatched frame says nothing, so it carries a notice

Hatch is the honest answer for one missing tile. For a frame where **every**
tile is missing it is not an answer at all: the rider sees diagonal lines, a
compass and a scale bar, and nothing on the panel says whether the device is
broken, the card is empty, or the ground is simply unbuilt. On a fresh device
that is the first frame of the product.

`MapActivity::drawNoDataNotice()`, called from `composeViewport()`, draws a
boxed notice over the hatch
when the whole range is missing.

**Only when every tile is missing.** A partially drawn map explains itself --
the rider can see where the data stops -- and a box over it would cover the map
they do have. The guard is the full-range mask, not a count threshold.

**Each variant comes from a state the device already knows:**

| State | Line under the title |
|---|---|
| `autoSyncPending_ > 0` | `Your phone is sending it now (N)` |
| link up, autosync on, nothing refused | `Auto sync on, the phone will fetch it` |
| link up, autosync on, a refusal pending under 60 s | `Not built yet, auto retry shortly` |
| link up, autosync on, a refusal pending over 60 s | `Not built yet, auto retry in N min` |
| link up, autosync off (the default) | `Auto sync is off` + `Get it from Home > Sync` |
| Observe keeps the radio down itself, autosync on | `Get it from Home > Sync` |
| no link | `Connect the phone app to get it` |
| the card never mounted | `Map card not readable` + `Check the SD card` |

Every variant **except the card one** ends with `Device is fine, map data is
missing`, because the fear the notice exists to answer is "I bought a broken
device", not "where are my tiles". With the card unreadable that line would be
the lie, so that branch does without it.

**And one case the notice gets wrong, on purpose rather than by accident.** A
card pulled *mid-ride* fails every tile exactly as unbuilt ground does, and
`Storage.ready()` only answers "it mounted at boot" -- so that rider is told the
device is fine. An `exists()` probe was tried and removed: SdFat answers a
directory lookup out of `FsCache` when the sector is resident, and a failed read
never updates `m_sector`, so the probe keeps returning true after the card is
gone (`FsCache::prepare()`). Closing this needs `MapTileSource` to report *why*
an open failed -- I/O error against not-found -- which it does not today.

**"Not built yet" is accurate, not a comfort.** A refusal is the phone's 404
against the CDN, and that 404 is what queues the build
(`../../docs/tile-autobuild.md`). The countdown is the refusal schedule this
store already keeps, read through `MissingTilesStore::msUntilNextRetryIn()`
-- the same `retryAtMs` that decides when autosync may ask again, so the text
cannot drift from the behaviour. Rectangle-scoped, and the per-tile half of it
lives in `MissingTileRetry.h` with host tests.

**The frame it needs is asked for, not waited for.** A full compose happens only
on `MapFollow::Action::ReAnchor`; `Skip` and `MoveMarker` never call
`composeViewport()`. So a rider who stops -- which is what you do when the
screen is blank -- would get "the phone will fetch it" and then no frame at all,
and the countdown would never appear. `refreshNoDataState()` requests one frame
on the 0 -> pending edge, and only that edge, so a ticking countdown costs no
redraws.

### No minutes unless the device knows the minutes

The first draft of this notice said "the first area takes 20 to 40 minutes".
That number is real and belongs to a different screen. It comes from a whole
city on the sync screen -- 55 tiles, 16 MB -- and the notice is about **one
viewport**, which is what autosync asks for: at most four tiles, and a
reactive-sync tile is 6 kB to 75 kB ("What the panel says while a batch runs",
below) against a city tile's 258 kB average. Over the 8.9 kB/s this link was
measured at, one screenful is seconds to a couple of minutes. The draft was
promising a wait roughly forty times too long.

So the box prints no duration it cannot source. The outstanding square count
comes from `autoSyncPending_`, the countdown from the refusal timer, and the
remaining-time estimate stays on the sync screen, which measures its own.

### Confirmed on hardware, 2026-11-14, X4 Pro

Flashed `env:x4pro` at `cfbc32ea`, a phone bridge connected over BLE, driven
with `pos` to ground the card does not cover:

- Right after the move: `Auto sync on, the phone will fetch it`.
- After the ask went out and the phone answered `skip` (the area is genuinely
  unbuilt): `Not built yet, auto retry shortly`, then
  `Not built yet, auto retry in 1 min` on a later frame. So the countdown came
  from a refusal that really happened over the radio.
- `mapAutoSyncTiles` toggled off over `CMD:SETTING`: the four-line
  `Auto sync is off` / `Get it from Home > Sync` variant.
- Bluetooth off on both phones, map re-entered: `Connect the phone app to get
  it`.
- **Negative tests both pass**: a viewport with 2 of 4 tiles present draws hatch
  and no box, and a fully covered viewport is untouched.
- Checked at zoom rungs 0, 4 and 6 -- the box is unchanged across the ladder.
**The hands-off run, 2026-11-15, and what it took to pass it.** Parked an X4
Pro on unbuilt sea, touched nothing afterwards -- no `pos`, no `redraw` -- and
watched the log. First attempt: every ask came back `nosource` over the radio
while the panel sat on `Your phone is sending it now (3)` indefinitely. The
redraw request existed by then, but it fired on the countdown *arming*, and at
that moment the fetching branch was still winning the ladder; by the time the
line would have changed, the edge was spent.

So the trigger is the **line**, not a branch. `noDataVariantFor()` is the one
copy of the ladder: the frame turns its answer into text, the main task
compares it with the last one and asks for a frame when it differs. Second
attempt logged `no-data notice: line changed (2 -> 3), asking for a frame` and
the panel, read without touching it, showed `Not built yet, auto retry in
2 min`. That is the feature working rather than being driven.

Variant changes only, never the ticking minutes: a full-panel redraw a minute
on e-ink is not worth a number nobody is watching.

**And the hardware check that "confirmed" the countdown was driven by
`redraw`.** The console command forces a compose, which is the frame the
product does not produce on its own -- so the pass proved the text and the
arithmetic and said nothing about whether a rider would ever see it. Found by
review, 2026-11-15, after two hardware passes had called it verified. **A
`CMD:` that makes something happen is not evidence the device makes it happen**
(parent `docs/research-rules.md`, "An instrument that answers correctly").

- **Second geometry, same day**: `env:t5s3pro` on a LilyGo T5 S3 Pro (960x540
  against the X4 Pro's 800x480). The box centres and the three lines fit
  without touching the side hints, so the width clamp holds on both panels.
  That board had no phone, so it drew the no-link variant.

### Second pass, 2026-11-15, after an adversarial review of the diff

The review found three real defects (see the commit history; the thread-safety
one is the reason `noDataRetryMs_` exists). The whole sweep was re-run on both
boards at `74f3316c`:

- **The fetching variant, with a real transfer this time**: `Your phone is
  sending it now (11)` while eleven tiles were actually on the wire. The first
  pass had only caught that variant as a transient.
- Then `Not built yet, auto retry shortly` once the supplier refused, the
  four-line `Auto sync is off` variant, and the no-link one. Negative cases
  again clean: 4 of 12 tiles present draws hatch and map with no box.
- The 960x540 panel re-checked with the clamp now taken from
  `GUI.sideButtonHintsRect()` rather than `kSideHintReservedPx`.

**Third pass, same day: the countdown leaked across a jump.** With the
viewport filter in and the store-wide figure gone, an X4 Pro parked over the
Black Sea until `auto retry shortly` appeared, then jumped 500 km east to
ground nothing had ever asked for -- and the first frame there printed the same
line. The filter was right and the timing was not: the published figure belongs
to the range the main task last saw, and the frame that *moves* is painted
before that task catches up. On e-ink that frame can sit for minutes.

`drawNoDataNotice()` compares the range it is drawing against `lastTileRange_`,
which still holds the previous frame's range at that point (the snapshot that
updates it is further down `composeViewport()`), and prints the countdown only
when they match. Verified by repeating the jump: the second frame at the parked
spot shows `Not built yet, auto retry shortly`, and the first frame 300 km away
shows `Auto sync on, the phone will fetch it`.

**Repeated on the T5 S3 Pro with a real phone, 2026-11-15.** That board runs
`mapGnssPosition=1`, so its map session owns the receiver and starts no radio
for a phone ("Autosync needs the phone link, so a GNSS session has none",
above) -- the setting has to go to 0 and the map be re-entered before any of
this is reachable there. **No pairing was needed**: the bridge scans for the
names in `BleLink.KNOWN_DEVICE_NAMES`, `LilyGoT5S3Map` among them, so it
attached by name as soon as the X4 Pro left the map and stopped advertising.
One reader at a time, in practice, because the phone holds one link.

The run then reproduced the whole chain on that panel: `autosync: asked for 1
tiles on screen`, `rx: skip 13 4882 3039 nosource`, `z13 4882/3039 refused,
not asking again`, the second frame at that range printing `Not built yet,
auto retry shortly`, and the first frame 300 km away printing `Auto sync on,
the phone will fetch it`. Both boards restored afterwards: `mapGnssPosition`
back to 1 and the X4 Pro back on the map, which is what the phone reconnects
to.

**Neither review round caught it.** Both found that the countdown was about the
wrong tiles, and the fix for the steady state was right; the extra frame only
showed up because the board was actually moved. Reviews read the code, the
board reads the behaviour.

**Two traps worth keeping.** A screenshot taken right after `CMD:SETTING
mapAutoSyncTiles 0` still showed the *previous* variant -- the frame had been
composed before the setting landed, and only a forced `redraw` showed the real
one. Read it as a defect and you would "fix" working code.

And ground that was bare on 2026-11-14 reported `tiles_ok=20, tiles_missing=0`
on 2026-11-15 without anyone asking for it: the first day's 404s queued the
build on the CDN, `tilequeue` built that ground overnight, and autosync pulled
it down. The loop this notice describes -- hatch, ask, 404, build, fetch --
closed on its own between two test sessions.

## A valid tile can still be a hole

`MapTileSource` counts a tile as unavailable when it has **no geometry in any
layer** (`MapTileReader::hasAnyGeometry()`), not only when it fails to open.

Such tiles exist on cards built before 2026-08-06. mapbuilder padded its fetch
bbox out to the coarsest LOD's tile grid but took tile identity from the
geometry, so every tile the padded extract happened to touch was written --
producing a ring of tiles holding one clipped sliver, or nothing at all
(../../docs/map-data-spec.md, "A tile is written only where the build was asked
to cover"). The builder no longer does this; the check stays because the cards
do.

Why it must count as unavailable rather than draw: the file is valid, so every
crc passes and nothing would hatch, `unavailableMask()` would stay clear, and no
entry would reach this store. The panel would show white -- **empty countryside**
-- over a square that is 13 km across at z11 and has never been surveyed. Hatch
says "no data here", which is the truth, and it is also the only state that gets
the tile onto the missing list where a fetch can ask for it.

The trade, stated plainly: a genuinely empty tile -- mid-lake, unmapped forest --
now hatches too. That is the safer of the two wrong answers. "No data" invites a
fetch; "empty countryside" invites riding into it.

## Where a hit comes from

`MapTileSource::unavailableMask()` already knows which tiles in the current
viewport are absent, truncated or crc32-mismatched
(`src/activities/map/MapTileSource.h:69-84`), but it is cleared on every
`begin()` call -- nothing accumulates it across resets or a power cycle.
`MapActivity::renderViewport()`'s existing hatch loop, which already walks
that mask tile-by-tile to draw the hatch pattern, is the one place that knows
each missing tile's real `(z, col, row)`. It calls
`MissingTilesStore::record()` for each one (`src/activities/map/MapActivity.cpp:774`).

## Storage format

`/.crosspoint/missing_tiles.json` on the SD card:

```json
{
  "tiles": [
    {"z": 14, "col": 8721, "row": 5632, "count": 3}
  ]
}
```

Capped at 200 entries (`MissingTilesStore::kMaxEntries`,
`src/MissingTilesStore.h:41`). Past the cap, a new tile evicts whichever
entry has the lowest count so far (`src/MissingTilesStore.cpp`, `record()`)
-- a tile seen once and never again is the least useful entry to keep.

## Write policy: rate-capped, and only on a real list change

Bumping an already-known tile's count does **not** by itself schedule an SD
write. Only a tile's *first* appearance (or an eviction swap) marks the store
dirty (`MissingTilesStore::dirty_`, `src/MissingTilesStore.h`). This matters
because a rider parked at the edge of coverage re-renders the same missing
tile on every viewport reset -- without this distinction every one of those
resets would look like a reason to write.

`MapActivity` arms its own timer the moment `isDirty()` first goes true after
a flush, and does not push it out further while more tiles keep arriving
(`src/activities/map/MapActivity.cpp:785-787`):

```cpp
if (MISSING_TILES.isDirty() && missingTilesSaveDueMs_ == 0) {
  missingTilesSaveDueMs_ = millis() + kMissingTilesSaveIntervalMs;
}
```

`kMissingTilesSaveIntervalMs` is 10 minutes (`src/activities/map/MapActivity.cpp:44`).
So: at most one SD write per 10 minutes of active list changes, not a settle
delay that resets on every new tile (that would mean a long coverage gap
never actually saves). `loop()` flushes when the deadline passes
(`src/activities/map/MapActivity.cpp:498-501`); `onExit()` always flushes
once, unconditionally, as a leave-the-screen checkpoint
(`src/activities/map/MapActivity.cpp:392`) -- `flushIfDirty()` is a no-op
when nothing changed, so this costs nothing on a session with no misses.

This is the same idea as `saveLaddersIfChanged()`'s debounce for ladder
settings, just on its own, much longer schedule and a different trigger
(list membership, not "some time since the last edit").

## Getting the list off the device: the `missing` command

`missing [<offset>]` on the map console prints the persisted list
(`src/activities/map/MapCommandParser.cpp`, `parseMissing()`;
`src/activities/map/MapCommandConsole.cpp`, `MapConsoleState::writeMissing()`).
Same command over both channels the console already has -- USB serial and the
BLE command characteristic -- because both feed the one shared
`MapConsoleState` (`src/activities/map/MapCommandConsole.h`).

`tiles` and `missing` are different things. `tiles` reports the current
viewport, at most 9 entries. `missing` reports every tile the device has ever
hatched, up to 200.

```
> missing
INFO missing_total=25
INFO missing_offset=0
INFO missing_12_2199_1416=7
...
INFO missing_next=20
OK
> missing 20
INFO missing_total=25
INFO missing_offset=20
...
INFO missing_next=done
OK
```

One entry per line, `missing_<z>_<col>_<row>=<count>`. `missing_next` is where
the next command should start, or `done`.

**Paged at 20 entries** (`MapConsoleState::kMissingPageSize`). Reply lines go
out as **batched** indications -- `MapBleConsole` packs as many whole lines as
the ATT payload holds (253 bytes at MTU 256) and each indication waits for the
peer's ATT confirm before the next goes out
(`BlePositionServer::sendCommandBlock()`). A confirm costs 0.7-1.5 s against
the Android app (measured 2026-08-13), so 200 lines one-per-indication would
hold the map activity's `loop()` for minutes; batched, a 20-entry page is two
or three indications. An offset past the end is an empty page, not an error --
that is what makes a paging loop's last request harmless.

One line per indication is what the code did until 2026-08-13, and it lost
lines rather than merely being slow -- `tile-freshness.md`, "The reply channel
dropped lines", has the measurement and why the confirm wait alone did not
save it.

`INFO missing=unavailable` means no store was wired to the console, which is
deliberately distinct from `missing_total=0`: a reader must not mistake a
build that never connected the two for a device that needs no tiles.

The console half never includes `MissingTilesStore.h` (ArduinoJson plus the
SD-backed `PersistableStore`, neither of which the native tests link).
`MapActivity` implements a small `IMissingTilesSource` adapter over the store
instead (`src/activities/map/MapActivity.cpp`), and the console pulls entries
through it by index rather than being handed a copy -- a copy of up to 200
entries would sit in DRAM and go stale the moment another tile hatched.

### Fetch priority: which tiles a reader gets first

Page 0 of a listing sorts the list into fetch priority
(`MissingTilesStore::sortByFetchPriority()`, policy in
`src/MissingTilePriority.h`); later pages walk the order page 0 fixed. A
fetch can be cut short -- the rider rides off, the battery goes, the phone
walks out of range -- so whatever finished should already be the useful part.

Primary key is the LOD tier: **regional (z12) first, overview (z11) second,
detail (z13) last**. Ride mode is the primary use case and opens at zoom step
2, which is regional (`src/activities/map/MapRideMode.h:27`,
`src/activities/map/MapViewport.h:28-34`), so that tier is the view the rider
actually looks at by default. Secondary key is hit count, descending, inside a
tier. A tile hatched once at regional therefore still beats a tile hatched
fifty times at detail: the tier says "the rider's normal view is incomplete
here", the count only says "a close-up would have been nice".

col/row break the last tie, so the order is total and the same list pages the
same way twice (`std::sort` is not stable).

Tuning knob, not a law: if a detail tile hatched constantly should ever
outrank a regional tile hatched once, the two keys collapse into one weighted
score instead of this strict lexicographic pair.

The sort does not mark the store dirty. Entry order in the JSON carries no
meaning -- `fromJson()` reads it back positionally -- so a reorder is not new
information and does not earn an SD write.

## Asking the phone to fill the gaps

**Sync map tiles** in the home menu, which opens `TileSyncActivity`
(`src/activities/map/TileSyncActivity.{h,cpp}`). Verified end to end on hardware
2026-08-06 -- see "Verified vs assumed" at the end. What happens, in order:

1. The store is sorted into fetch priority and its size is the fetch's total.
2. The skip tally is cleared, so the failure count on screen belongs to this
   fetch (`MapConsoleState::clearSkips()`).
3. The screen waits for a phone to subscribe to the command characteristic, and
   says so. When one does, the device sends `NEED_TILES <count> fmt <version>`
   as an **unsolicited indication** -- the one place the device starts a
   conversation instead of answering one.
4. The phone pages the list with `missing` and pushes tiles back over the
   transfer channel (`docs/ble-map-transfer-protocol.md` in the parent repo).
5. The progress screen counts arrivals and skips until they add up to the
   total.

### The link's real parameters are logged now

`info` reports `mtu` and `chunk_payload`, and the server logs the negotiated MTU
and the connection interval when a central connects
(`lib/BlePositionServer/src/BlePositionServer.cpp`, `ServerCallbacks::onConnect`
and `onMTUChange`). Step 1 of `docs/optimization/03-ble-link.md`, and the reason
it comes first: everything about transfer speed depends on two numbers the
**central** decides, and neither can be inferred from a return value.

At the 23-byte default MTU a chunk carries 15 bytes of file. At 256 it carries
248. That is the difference between a "fill the gaps" button worth pressing and
one nobody presses twice, and until this landed the device could not say which
link it had. A phone-side developer cannot see the number from their end at all,
which is why it is on the console and not only in the log.

Reported as a provider, not a pushed value: the MTU changes when a central
connects, and a number pushed once would report the last link's MTU forever. It
reads 0 with nothing connected, and `info` then omits both lines rather than
claiming an MTU of zero.

### Waiting for the phone is a state, not a failure

`sendCommandReply()` cannot tell you whether anybody is listening: NimBLE
accepts an indication into its one-slot queue with nobody subscribed, so its
return value is not evidence a phone heard anything. Measured on hardware
2026-08-06 -- the screen logged "asked for 29 tiles" into an empty room and then
sat at 0 of 29 with nothing to explain itself.

So the subscription is tracked directly (`BlePositionServer::isCommandSubscribed()`,
an `onSubscribe` callback because NimBLE-Arduino has no `getSubscribedCount()`),
and the screen has a real Waiting phase: it says it is waiting, says the channel
is Bluetooth, and says what would make it start. The ask goes out when a phone
subscribes, so opening the screen before the app is ready is the normal case
rather than a miss. A phone that walks off mid-sync puts it back to waiting
instead of leaving a bar that will never move again -- and "no phone has ever
turned up" and "the phone was here and left" get different words, because one is
a setup problem and the other is range.

The subscription is also cleared on disconnect. NimBLE does not fire
`onSubscribe(0)` when a link simply drops, so without that the screen would
believe a phone was there long after it walked away.

An empty list says "no missing tiles" and stops there: the rider picked the menu
item and is owed an answer.

### The format version is part of the ask

`fmt <version>` in `NEED_TILES` is `MapTileReader::kFormatVersion`
(`src/activities/map/MapTileReader.h`) -- the one `.tib` version this build
reads, checked for exact equality in `parseHeader()`
(`src/activities/map/MapTileReader.cpp:85`). `info` reports the same number as
`INFO tile_fmt=<version>`, so a builder can ask without starting a fetch.

### The ask itself used to get truncated -- fixed 2026-08-15

**Measured on hardware 2026-08-14/15.** `NEED_TILES 102 fmt 3\n` (21 bytes)
never reached the phone. `BlePositionServer::sendCommandBlock()`
(`lib/BlePositionServer/src/BlePositionServer.cpp:507`) used to hand the whole
`len` to one `indicate()` call with no regard for `commandPayloadBytes()`.
When `len` exceeds the negotiated ATT payload, the controller silently drops
the tail -- `indicate()` still returns `true`, so the caller believes the
whole line went out.

The ask is exactly the caller that hits this. `askForTiles()`
(`src/activities/map/TileSyncActivity.cpp:314`) fires the moment
`phoneListening()` turns true (`trackPhone()`,
`src/activities/map/TileSyncActivity.cpp:372`) -- the instant the phone
subscribes to the command characteristic, which on a fresh connection is
*before* the MTU exchange completes. `negotiatedMtu()` is still 0 then, so
`commandPayloadBytes()`
(`lib/BlePositionServer/include/BlePositionServer.h:213`) floors at 20.
`sendCommandReply()` appends `\n`
(`lib/BlePositionServer/src/BlePositionServer.cpp:501`), so a 3-digit tile
count pushes the line to 21 bytes -- one over the 20-byte floor -- and the
trailing `\n` is what gets cut.

The phone's own line reassembler splits only on `\n` (`BleLink.kt:1362`), so a
line missing its terminator sits in its buffer forever with nothing to flush
it. Nothing on the phone side logs an error for this: its session log shows
`tiles_ready` and the `mtu` bump a few ms later, and no `NEED_TILES` line at
all. Device serial for one such run (uptime ms):

```
704620  command channel subscribed
704629  phone subscribed, asking
704642  asked for 102 tiles
704665  MTU now 256, file payload 248 bytes per chunk
734652  no answer for 30000 ms, 0 landed, 0 skipped
```

The ask went out 23 ms before the MTU rose. Size dependence confirms the
mechanism: `NEED_TILES 4 fmt 3\n` (19 bytes) and `NEED_TILES 99 fmt 3\n` (20
bytes, fits exactly) both work; `NEED_TILES 102 fmt 3\n` (21 bytes) is the
first size that breaks. Any ask for a 3-digit tile count landed on a
pre-MTU-exchange link fails this way.

**Fixed by chunking inside `sendCommandBlock()`**, not by special-casing this
one caller. It now splits `text`/`len` into consecutive pieces of at most
`commandPayloadBytes()` and sends each piece through the existing
retry-and-confirm loop, one confirm per chunk
(`sendCommandChunk()`, `lib/BlePositionServer/src/BlePositionServer.cpp:547`).
Splitting mid-line is safe: the receiver reassembles a byte stream and only
splits on `\n` itself (`BleLink.kt:265`), so a line arriving as two
indications reads identically to one arriving as one. A chunk that fails
aborts the whole block and logs how many of the total bytes made it -- a
half-delivered reply is a distinct, more confusing failure than none at all,
and the log now says so.

**Not changed:** whether `askForTiles()` should wait for a negotiated MTU
before asking. Chunking repairs the failure regardless of when the ask fires,
and a wait risks the opposite failure -- a central that never completes an
MTU exchange would mean the ask never goes out. Leaving `askForTiles()` as-is
is deliberate, not an oversight.

Verified: read off the code, plus the hardware log above (2026-08-14/15) that
found the bug. The fix's own re-run on hardware is **open** -- what would
settle it: repeat the same 102-tile ask on a link with MTU still 0 and watch
the phone actually log a `NEED_TILES` this time.

Without it the feature quietly defeats itself. A tile built to another version
transfers fine, passes CRC32 and gets renamed into place; the transfer reports
`OK`, so `drainTransferredTiles()` drops the entry from the list. Then the next
render opens the file, the reader refuses it on the version, the map hatches the
same square, and `record()` puts it straight back on the list. The next fetch
asks for the same tile again. **The waste repeats every fetch, not once.**

The device does not verify the header of an arriving tile before clearing its
entry, and deliberately so: the receiver deals in bytes and paths, not tiles
(the same channel carries route and style pushes), and re-opening every arrival
to parse a header would put an SD read on the arrival path for a case the
`fmt` handshake already covers. The system is self-correcting either way -- an
unreadable tile is re-hatched and re-recorded on the next render, so the list
never keeps a lie for long. If `fmt` ever has to be *enforced* device-side
rather than trusted, validating the header in `drainTransferredTiles()` before
`forget()` is the place.

### `skip <z> <col> <row> [<reason>]`

The phone saying it cannot supply a tile
(`src/activities/map/MapCommandParser.cpp`, `parseSkip()`). Without it the
progress screen would wait for a file that is never coming.

A skip is **counted, not acted on**: the tile is still missing, so it stays on
the list. Only an arrival removes an entry. `<reason>` is one free-form word
for the log -- the screen shows a count.

### An arriving tile clears its entry

`MissingTilesStore::forget()`, driven from
`MapActivity::drainTransferredTiles()`. A landed file's path is the only place
the transfer knows which entry it answered, so `MapTransferReceiver` parses it
(`src/activities/map/MapTilePath.h`) and publishes the coordinate; a non-tile
push -- a route, a style -- parses false and clears nothing.

**The removal happens on the activity task, not where the file lands.** The
store's other writer is `record()` from `renderViewport()`, i.e. the activity
task, and `std::vector` with a second writer on the NimBLE host task is
corruption waiting for a coincidence. So the host task publishes
`Status::lastTile` plus a `tileSeq` counter and the activity task acts on the
change (`src/activities/map/MapTransferReceiver.h`). Two tiles landing between
two `loop()` iterations would collapse into one removal; a file takes seconds
and `loop()` runs continuously, and the cost would be one stale entry the next
fetch asks for again.

Unlike a reorder, a removal **does** mark the store dirty. A list that still
asks for tiles already on the card would have the phone send them all again
after a restart.

### A corrupt arrival is never refused, so it is re-fetched forever (2026-08-23)

**Measured in the desktop simulator** (`simulator.md`, "BLE"): the real firmware
over a fake radio, with a local fake CDN serving two damaged tiles. **Nothing
here ran on hardware; there is no device.** This is a data-cost bug on the
rider's phone, not a rendering bug.

The rendering half is correct and worth saying first. A damaged `.tib` is
detected -- absent, truncated or header-crc32-mismatched all take the same
branch (`src/activities/map/MapTileSource.cpp:116-125`) -- it is hatched, and
**no garbage geometry ever reaches the screen.** One tile with its format
version field flipped from 3 to 99 and one with a byte flipped 26 KB into its
body produced `14 ways` instead of `623` and both squares hatched.

The demand bookkeeping is where it goes wrong. `drainTransferredTiles()` calls
`MISSING_TILES.forget(z, col, row)` on **any** landed tile
(`src/activities/map/MapActivity.cpp:881`): the store learns "this tile
arrived", never "this tile is usable". The next render re-opens it, fails,
hatches it, and re-`record()`s it at count 1 with no refusal
(`src/activities/map/MapActivity.cpp:5105-5106`). It is `fetchable` again, and
the only brake left is the 60 s rate cap (`kAutoSyncIntervalMs`,
`src/activities/map/MapActivity.cpp:94`).

Measured over 145 s: **three full rounds, both tiles pushed each time.**

```
[  4773] autosync: asked for 2 tiles on screen
[  4882] [MAPXFER] done /trailink/base/12/2267/1403.tib, 34809 bytes, crc 3d6e1662
[  4900] [MAPXFER] done /trailink/base/12/2267/1404.tib, 52190 bytes, crc ed5d34fd
[  4886] z12 2267/1403 arrived, dropped from the list
[  4909] z12 2267/1404 arrived, dropped from the list
[  9930] reset z12 ...: 1 tiles ok, 1 missing (mask 0x3), 14 ways, 0 filtered, 1 places, 29630 bytes
[ 64795] autosync: asked for 2 tiles on screen        <-- 60 s later, both pushed again
[124809] autosync: asked for 2 tiles on screen        <-- and again
```

87 KB of the rider's mobile data per round, so about **5.2 MB/hour on a tile
that will never render**, against roughly **87 KB/hour** the same tile costs if
the phone answers `skip` and the refusal schedule reaches its 60-minute cap. A
factor of about 60, forever, for as long as the rider stays in that viewport.

The transfer layer has nothing to complain about, which is the point: the CRC in
the `begin` frame was computed over the damaged bytes, so the file arrived
exactly as declared. A corrupt tile is a *tile* integrity failure, and only the
tile reader sees it.

**What would fix it:** the arrival path already knows whether the tile opens --
it is the next render that finds out. Feeding that result back, so a tile that
fails to open after arriving is marked refused rather than merely forgotten, is
the same shape as the ping-pong guard `StaleTilesList` already has for a tile
reported stale twice (`MapActivity.cpp:866-879`). Not attempted here.

**Open -- needs hardware:** nothing about the mechanism, which is arithmetic and
read off the code. What hardware would add is whether a real CDN ever serves a
tile that passes the transfer CRC and fails the tile CRC. Today's only known
route to that is a build bug on our side, which makes this a small-probability,
high-cost failure rather than a common one.

### The tile-count log line mixes a per-pass counter with a per-frame mask

`1 tiles ok, 1 missing (mask 0x3)` reads like a bug and is not, and it took a
reading of the header comment to be sure. Worth one paragraph here because that
log line is the first thing anyone reads.

`tilesOpened_` and `tilesUnavailable_` are reset per render **pass**
(`src/activities/map/MapTileSource.cpp:101-102`, in `startPass()`), while
`unavailableMask_` accumulates across every pass of the frame and is cleared
only by `begin()` -- stated at `src/activities/map/MapTileSource.h:106-113`. The
log line prints all three together
(`src/activities/map/MapActivity.cpp:5312-5317`). So a tile that opens on one
pass and fails on another sets its mask bit while the last pass counts it as
opened, and **the two counts need not sum to `popcount(mask)`**. The counters
describe a pass; the mask describes the frame. A corrupt tile makes them
visibly disagree.

### The `tileSeq` collapse race is reproducible, and costs slightly more than the comment says

The comment at `src/activities/map/MapTransferReceiver.h:148-151` prices this as
theoretical: "Two tiles landing between two `loop()` iterations would collapse
into one removal here. A whole file takes seconds and `loop()` runs
continuously, so this is a theoretical race, and its cost is one stale entry
that the next fetch asks for again -- not corruption."

**It fired on the first attempt in the simulator**, because two files landed
13 ms apart (`done` at 64863 and 64876) where a real radio would put them
seconds apart. So it is reachable, and the mechanism is confirmed. **It is not
evidence the race matters on device today** -- the simulator's speed is the only
reason it was reachable.

What the run adds is the price. Besides the stale entry, the **ask never
settles**, so `autoSyncPending_` holds the next ask off for the full
`kAutoSyncQuietMs`:

```
[112888] autosync: 1 tiles unanswered for 45s, giving up
```

That is a 45 s stall on top of one re-ask. Still not corruption, and still not
worth a lock -- but it becomes reachable the moment a faster transport lands.
Wi-Fi Fast Sync sits exactly in this window.


## Autosync: the map screen asking for what it just hatched

**Off by default.** Settings > Map > *Auto-sync tiles*
(`SettingsList.h`, `CrossPointSettings::mapAutoSyncTiles`). On, a frame that had
to hatch anything asks the connected phone for exactly those tiles, and the map
redraws itself when they land.

This is the mid-ride case the sync screen above deliberately is not. Nobody
opens a second screen at a junction, and the tiles that matter there are the
nine on the panel, not the two hundred in the store.

**It cost no new activity and no new allocation.** Everything it needs was
already on the map screen: `BlePositionServer::begin()` and `transfer_.attach()`
in `onEnter()` (`src/activities/map/MapActivity.cpp`), the command console the
phone answers on, and the store the hatch loop already writes to.

What was added, counted rather than estimated (2026-08-07): one setting byte,
**11** members on `MapActivity` (7 for autosync, 4 for the header row's drawn
state), and **158 non-comment lines** in `MapActivity.cpp` plus the store's
`markRefused`/`isRefused` and the Settings-screen wiring. Every member is on an
activity that is allocated once per screen entry, so none of it is resident while
the map is closed.

### The conversation

`NEED_TILES <count> fmt <version> view`, an unsolicited indication -- the sync
screen's ask with one extra word. `view` tells the phone to answer from `tiles`
(the current viewport, at most 32 entries, each flagged `missing` or `ok`)
rather than page `missing` (everything, up to 200). Full wire detail in
`../../docs/ble-map-transfer-protocol.md`, "The `view` ask".

The count is computed in the hatch loop itself
(`MapActivity::drawMapLayers()`): it already walks each missing tile to draw the
hatch and record it, so counting there costs nothing. It is **published, not
acted on** -- `autoSyncWantCount_` is read by `loop()`. A render must not start
a BLE conversation part-way through drawing a frame.

### Three rules, none of them optional

**Viewport only.** See above. The rest is what the sync screen is for.

**A refused tile backs off; it is not asked for again straight away.** `skip`
used to be counted and nothing else. Then (2026-08-07) it set a permanent
`MissingTileHit::refused` flag. Since **2026-08-12** it sets a *schedule*:
`MissingTilesStore::markRefused(z, col, row, nowMs)` bumps
`MissingTileHit::refusals` and writes `retryAtMs`, and `drawMapLayers()` asks
`isRefused(z, col, row, millis())` -- a question about now, not a verdict.

Why it changed: a refusal used to mean "nobody has this tile". It now means
"the CDN has not built it **yet**". The phone's own 404 is what queues the build
(`../../docs/tile-autobuild.md`) and a real build measured **41 s** from 404 to
tiles on disk, so a permanent refusal threw away the tile the rider's own miss
had just caused to exist.

The delay doubles per refusal and then stops growing
(`MissingTilesStore::refusalDelayMs()`, `kRefusalBaseMs` 90 s, `kRefusalMaxMs`
60 min):

| refusals | next ask no earlier than |
|---|---|
| 1 | +90 s |
| 2 | +3 min |
| 3 | +6 min |
| 4 | +12 min |
| 5 | +24 min |
| 6 and up | +60 min |

90 s is chosen against the build time above: the second ask has to land after
the build and while the rider can still see the square. The hour cap is what
keeps the original protection -- a rider parked where no tile will ever exist
pays one ask an hour on their own mobile data, not one every 90 s, and without
any cap at all they would beg forever on **every viewport reset** (which is why
`record()` distinguishes a first appearance from a count bump, above).

The entry is never dropped for being refused: the same list is the demand record
the laptop side reads off the card, and a tile nobody can supply is exactly the
thing worth knowing about.

The comparison is `(int32_t)(nowMs - retryAtMs) < 0`, not `nowMs < retryAtMs`:
`millis()` wraps every ~49 days and the plain compare would read a wrapped clock
as "refused for another 49 days". `retryAtMs == 0` means askable, so a schedule
landing exactly on a wrapped zero is nudged to 1.

Cost, and this one is arithmetic rather than measured -- **needs the host-side
`sizeof` check the old flag got**: the `uint8_t` counter still lands in the
padding at offset 1, but `retryAtMs` grows the struct from **16 to 20 bytes**, so
the 200-entry cap goes from 3.2 KB to **4.0 KB**. Neither field is persisted --
both are `millis()`-relative, which means nothing across a reboot, and a reboot
is another natural moment to try again.

Anything added to this struct should be measured the same way. "It will fit in
the padding" is a claim about the compiler, not about the code.

**One ask per `kAutoSyncIntervalMs`** (60 s, `MapActivity.cpp`), and never a
second while the first is outstanding. A rate cap, not a settle timer: more
hatching does not push the next ask further out.

### The transfer icon

Left of the Bluetooth logo in the header row
(`MapActivity::drawHeaderStatus()`). Lit while `autoSyncPending_ > 0` -- tiles
asked for and not yet settled by an arrival or a `skip`. A baked Lucide glyph
(two opposite arrows, `arrow-left-right`) since 2026-08-31; a hand-drawn globe
(circle, equator, meridian) before that -- see `docs/map-header-status.md` for
the change.

The device has no radio that reaches the internet; the phone does. The glyph is
still honest about the thing that matters to the rider: **mobile data is being
spent on their behalf right now.**

It should cost **two waveform passes per fetch, not per tile** -- the row is
repainted only when its state actually flips, and only the strip, through
`displayBufferWindow()`. Read off the code, **not counted on hardware**: a
successful windowed repaint logs nothing, so counting them needs a build that
says when it repaints. The row, its geometry and its repaint policy are their own
topic: [`map-header-status.md`](map-header-status.md).

### Every arrival owes a redraw -- not just the one that settles an ask

`drainTransferredTiles()` arms `arrivalRedrawDueMs_` whenever `forget()` removed
an entry, **whatever the ask is doing**. The panel is hatching a square the card
now holds, and that is the one thing hatch must never mean.

Tying the redraw to an ask settling was the first version and it was visibly
wrong: a tile that arrived outside an ask -- pushed by hand, or landing after its
ask had already expired -- was filed away while the map kept the hatch. Seen on
the panel 2026-08-07.

It is a **settle** timer (`kArrivalRedrawSettleMs`, 5 s), pushed out by each new
arrival, not a rate cap. Arrivals come in bursts, each redraw is the better part
of two seconds of waveform, and the frame worth spending is the one after the
last tile. It is also deliberately not `armRedraw()`'s deadline: a button press
must not be made to wait behind a transfer.

### The settle can expire mid-transfer -- deferred, not fired, since 2026-08-14

**Measured on hardware 2026-08-14**: the phone app moves bytes at ~9.0 kB/s
(81,774 B in 9.08 s). At that rate any tile over ~45 KB takes longer than the
5 s settle, so the timer armed by *one* arrival routinely expires while the
*next* tile of the same fetch is still streaming in -- a 60-70 KB tile put the
redraw at 63-73% of the following tile, observed on the panel four times as
the phone's progress bar slowing and stopping.

Rendering there is wrong twice over: the frame is about to be superseded by
the tile still incoming, so the waveform pass is wasted, and the multi-second
refresh it costs is long enough to expire the BLE supervision timeout and
drop the link (see "What actually kills the link" below).

`MapActivity::loop()` (`src/activities/map/MapActivity.cpp:1965-1974`) now
checks `transfer_.status().active` when `arrivalRedrawDueMs_` expires. If a
transfer is still moving bytes, it re-arms the settle instead of rendering,
so the redraw happens once the channel goes quiet -- the same coalescing the
settle already does for a burst of arrivals, extended over the gap between
two tiles of one fetch.

**No bound on that deferral, on purpose.** The first version of this change
capped the defer at 30 s so a long multi-tile fetch that never goes quiet
would still redraw. **Measured on hardware 2026-08-14**: forcing a redraw
mid-transfer is not merely a wasted waveform, it is reproducibly fatal to
the fetch -- the maintainer pressed zoom on purpose while a transfer was in
flight, which forces an immediate `renderCurrent()` (that call site is
untouched by this change, see below), and the transfer died: the phone
reported `link lost`. A bound that eventually forces the same render is a
scheduled version of the same kill, not a safety net, so it was removed
(`src/activities/map/MapActivity.cpp:104-120` -- the constant and the
rejection are both gone, replaced by a comment explaining why). The redraw
now waits for `active` to go false, however long that takes. A bound belongs
back in `loop()` once a mid-transfer render stops being fatal.

**What actually kills the link -- measured 2026-08-14.** The first hypothesis
was the shared SPI bus: panel and SD card both call `SPI.begin` on the global
`SPI` (`EpdBus.cpp:48`, `SDCardManager.cpp:96`). **Rejected on analysis**:
`HalStorage` serialises every SD access behind `storageMutex`, SdFat's
`SHARED_SPI` mode closes its transaction per sector operation, and the
expensive part of a refresh -- the 0.5-1.7 s waveform wait -- holds no SPI
transaction at all. The real cause is the BLE supervision timeout: **57 of 57
disconnects on the maintainer's live ride came back `gatt_status: 8`**
(Android's `GATT_CONN_TIMEOUT`, HCI reason `0x08`), with zero disconnects
from any other cause, against the 4 s the transfer-active parameter set was
asking for. A render plus panel refresh simply outlasts 4 s. The fix raises
both parameter sets to 20 s -- `kConnParamsFastTimeoutUnits` and
`kConnParamsIdleTimeoutUnits`, `lib/BlePositionServer/include/BlePositionServer.h`,
full measurement in `docs/power-management.md`, "T6.2".

**Still open**: *why* a render stalls the link layer for seconds at all. The
controller task runs at a higher priority than the activity task and the
panel path never masks interrupts, so the mechanism by which a refresh
starves the LL is not established. Until the 20 s timeout is confirmed on
hardware to end the kills, the unbounded deferral above stays as belt and
braces.

**The starvation case, partly closed 2026-08-14.** `arrivalRedrawDueMs_` only
clears when `transfer_.status().active` is false at the moment it expires.
`active_` (`MapTransferReceiver.h:213`, `MapTransferReceiver.cpp:317,441,494`)
goes false on a completed transfer, an abort opcode from the phone (`kOpAbort`,
`MapTransferReceiver.cpp:208-214`), a NimBLE disconnect (`hooks.onDisconnect`
-> `abandon(nullptr)`, `MapTransferReceiver.cpp:124,169-177`), or the
activity's own `detach()` on `onExit()` (`MapActivity.cpp:1722`, which blocks
until any in-flight frame finishes and then abandons the transfer). But per
`MapTransferReceiver.h:77-82`, **the only idle timeout on a stalled transfer
fires from the *next* begin frame**, not from a poll: "that reclaim is the
only timeout, and it deliberately happens on the host task when the next
begin arrives rather than from a poll on the activity task." So a transfer
that goes silent -- bytes stop, no abort opcode, no disconnect, and no new
begin ever arrives, exactly the shape of a dead-but-still-connected link --
used to leave `active_` true and `arrivalRedrawDueMs_` armed **forever**, for
as long as the rider stayed on the map screen.

**Closed for the case an autosync ask is outstanding.**
`MapActivity::expireAutoSync()` (`MapActivity.cpp:1023-1080`) already owns a
second, independent proof of silence: `kAutoSyncQuietMs` (45 s) with
`transfer_.status().completedBytes + received` unchanged, re-armed on every
real byte (`MapActivity.cpp:1034-1039`). Reaching its give-up branch means
the one transfer the receiver can have in flight (`MapTransferReceiver.h:77`,
"one transfer at a time") is not merely slow, it is not moving at all. At
that point (`MapActivity.cpp:1048-1080`) it now also clears
`arrivalRedrawDueMs_` and renders directly, instead of only clearing
`autoSyncPending_`/`autoSyncDeadlineMs_` as before. Read off the code, not
yet forced on hardware -- the failure mode this closes (a dead-but-connected
link) is not one that can be triggered on demand the way the mid-transfer
kill above was.

Rendered from `expireAutoSync()` itself rather than by clearing the
receiver's stuck `active_`: writing `MapTransferReceiver` state from the
activity task without the host-task handshake `detach()` uses (closing
`FrameGate` and waiting a frame out, `src/activities/map/MapTransferGate.h`) is exactly the two-tasks-mutate-the-same-state shape T3.2 exists
to prevent, and adding a second such path was rejected for that reason. This
fix only reads `transfer_.status()` -- the pattern every other call site
here already uses -- and renders on its own account.

**Still open: the unsolicited push.** `expireAutoSync()` returns immediately
when `autoSyncPending_ == 0` (`MapActivity.cpp:1024`), so it only ever runs
while an autosync ask is outstanding. A tile the phone sends on its own with
no ask behind it -- a stale tile pushed after a freshness check, or a route
push -- arms `arrivalRedrawDueMs_` the same way (`MapActivity.cpp:722,750`)
but never touches `autoSyncPending_`, so `expireAutoSync()`'s give-up branch
never runs for it. If that push's transfer goes silent the same
dead-but-connected way, the redraw it owes is still starved forever. Closing
that would need either a periodic idle check on the receiver side (the
change `MapTransferReceiver.h:77-82` already explains why it avoids) or some
other proof-of-silence source that does not depend on an ask being open --
neither exists today. Leaving the map screen unwinds either case regardless
(`onExit()` -> `detach()` -> `abandon()`), because the whole activity is
deleted then.

Every other `renderCurrent()` call site -- zoom, pan, orientation, mode, menu
close -- is unchanged: those are rider-initiated and still render immediately.
Only the automatic post-arrival redraw defers. That is also why zooming
mid-transfer was able to reproduce the kill above: this change does not (and
must not) make a button press wait on a transfer.

### When an ask ends

- **Every tile settled** -- arrivals plus skips reach the count. The globe goes
  out. Any redraw owed was already armed by the arrivals themselves; a run where
  every answer was `skip` owes none, because the panel's hatch is still the right
  picture.
- **`kAutoSyncQuietMs` (45 s) with no bytes moving.** The deadline is on
  **silence, not on elapsed time**: `expireAutoSync()` rearms it every time the
  receiver's byte counters move, so a slow transfer stays alive and only a phone
  that walked away ends the ask.

  A flat three-minute budget for the whole ask was the first version, and the
  panel showed why it was wrong: **395 KB at 2.6 kB/s is 147 s for one tile**
  (measured 2026-08-07), so the ask expired mid-transfer and the tile that landed
  afterwards had no ask left to settle. Detail tiles twice that size exist on the
  card.
- **The rider leaves the map** -- `onExit()` sends `FETCH_CANCEL`, the same word
  `TileSyncActivity::leave()` sends and for the same reason: the abort opcode is
  a frame the central writes, so a peripheral's only cancel is on the command
  channel.

### What this fixed on the way past

Arrivals on the map screen cleared nothing from the store -- the regression from
`412e0ed9` noted at the top of this doc. `MapActivity::drainTransferredTiles()`
now exists, so a tile pushed while the map is up drops its own entry, and the
next sync stops asking for tiles the card already holds.

### A subscription is a subscription, notify or indicate

The command characteristic is created `WRITE | NOTIFY | INDICATE`
(`lib/BlePositionServer/src/BlePositionServer.cpp:232-233`), so the **central**
picks which. BlueZ picks notify; the Android app picks indicate.

`CommandCharCallbacks::onSubscribe` used to count only the indication bit, and
that quietly broke autosync for every notify-subscribing client:

- Replies reached them perfectly well. `onStatus` fires for a notification too,
  so `sendCommandReply()`'s confirm wait returns normally.
- But `isCommandSubscribed()` answered false, so **every unsolicited ask was
  withheld** -- `NEED_TILES` from this screen and from the sync screen both.

Measured on hardware 2026-08-07: a bleak client connected, subscribed, ran
`tiles` and received all four reply lines, while the device logged `command
channel unsubscribed` and never asked for anything. It now counts either bit
(`subValue & 0x0003`).

The transfer *status* characteristic still counts indications only, and there
the asymmetry is not a choice: it is created `INDICATE`-only, so notify is not a
subscription a central can make.

**Anything that gates behaviour on somebody listening should use
`isCommandSubscribed()`, never the reply path's return value.** `indicate()`
succeeds into an empty room.

### The transfer path, driven end to end (2026-08-23)

**Measured in the desktop simulator** (`simulator.md`, "BLE"). **No hardware;
there is no device.** Twenty-odd cases, each with a positive control -- the same
frame with one field changed, accepted -- so a refusal cannot be passing for the
wrong reason.

**Every refusal the protocol specifies fired, with the reason it specifies, and
every boundary tested was exact.** `bad path` (a `..` component, a leading `/`, a
trailing `/`, an empty component, a backslash, a control byte, non-ASCII),
`bad path length` (80 bytes accepted, 81 refused), `bad length` (8388608
accepted, 8388609 refused, 0 refused, 1 accepted), `status not subscribed`,
`busy`, `no transfer`, `bad opcode`, `short chunk`, `offset`, `overrun`,
`crc mismatch`, `aborted`, `screen closed`, `open failed`, and the 30 s stale
reclaim (5 s idle refused, 31 s idle reclaimed). The `..` check is component-wise
rather than a substring search: `base/a..b.tib` is accepted, which is the
documented behaviour. The backslash case was pinned with three paths of identical
length differing in one byte.

**The whole-file CRC is read back off the card, not accumulated over the
chunks.** Proved rather than cited: the simulated SD is a host directory, so one
byte of the `.part` was flipped from outside **while the transfer was still
streaming**, every byte on the wire staying correct. The device answered
`ERR crc mismatch` (`crc mismatch: got 040154f1, declared 8fa4fc2c`). An
accumulate-over-chunks CRC would have passed. So `OK` really does mean the card
holds those bytes.

**A pushed tile is decoded and re-read by `MapTileReader`**, four ways in one
run: the `OK` line's CRC, a forced viewport reset that read `2 tiles ok, 0
missing, 623 ways, 1152 filtered, 6 places, 145961 bytes` -- byte-identical
counts to a pristine card -- the device reporting the tile's `content_id` as the
value an independent parser derives from the source file's six layer CRCs, and
`cmp` on the landed file.

Five residues, none of them a broken refusal, all of them invisible from the
status channel:

- **A refused, aborted or dropped transfer leaves its parent directories
  behind.** `begin` creates them before anything is written
  (`src/activities/map/MapTransferReceiver.cpp:300-308`) and nothing removes
  them. Thirteen empty directories after one run of the cases above. Harmless
  for a phone pushing tiles; for an unauthenticated peer it is an unbounded
  directory-creation primitive on the rider's card, one directory entry per
  frame.
- **A peer can hold a transfer open and make the rider's own phone see
  `ERR busy` for 30 s.** `src/activities/map/MapTransferReceiver.cpp:278-287`,
  `kStaleTransferMs = 30000` (`MapTransferReceiver.h:167`). Bounded and
  self-healing, and there is no ownership check to appeal to.
- **A refusal that cannot be indicated is parked and delivered on the next
  subscribe**, inside the same connection. A sender that subscribes *after* its
  first `begin` therefore reads a verdict belonging to a frame it has already
  given up on. Parked lines are cleared on disconnect
  (`lib/BlePositionServer/src/BlePositionServer.cpp:727-731`) and on `begin()`
  (`:347-350`), so the hazard is confined to one connection, and ordering saves a
  correct sender: the stale `ERR` arrives *before* the live `RDY`. Worth one line
  in the protocol doc.
- **`MapTransferReceiver` never bounds an arriving frame against
  `BlePositionServer::transferPayloadBytes()`.** On device the ATT bearer is the
  only thing that does. Not testable in the simulator, which accepts an over-MTU
  write on purpose (a real central turns one into a long write, so a client
  cannot honestly reject it locally). Informational: fine on hardware, and
  something to remember before trusting any frame-size test done here.
- **`base/./x.tib` is accepted.** A `.` component is not an escape, so this is
  cosmetic -- listed only so it is not rediscovered as a hole.

Two documented refusal reasons could not be reached, and both are simulator
limits rather than firmware questions. `mkdir failed` is unreachable because the
simulator's `mkdir` returns true on `EEXIST`, so a file blocking a directory name
fails the *open* instead. `write failed` needs a full card, and the simulated
card is a directory on a multi-gigabyte host filesystem; a size-limited loop
filesystem would settle it.

**Why the path check is a security boundary and not hygiene.** Paths are joined
as `<root>/<rel>` with `snprintf` and no normalisation
(`src/activities/map/MapTransferReceiver.cpp:289-290`), root `/explorink`. One
accepted `..` reaches the card root, where `.crosspoint/settings.json` lives. The
check holds today, on live code, against every escape tried. What it does **not**
bound is the legitimate surface: any safe relative path under the root is
writable, `pins/pins.log` included, by anyone in radio range. That is the
documented design ("the channel carries any file"), and this run makes it
concrete -- see `ble-advertising.md`, "What the open channel now demonstrably
allows", and T-222.

### Verified vs assumed (autosync)

- **Verified end to end on hardware, 2026-08-07** (this branch, `fmt 3`, a
  laptop standing in for the phone via `tools/autosync_gate.py` in the parent
  repo). Every step of the gate passed:
  - **The ask goes out unprompted and is viewport-scoped**: `NEED_TILES 4 fmt 3
    view` after a frame that hatched 4 tiles, and `NEED_TILES 2 fmt 3 view` at a
    second gap. **The latency was not measured** -- the gate waits 20 s for the
    frame before it looks, so all that is known is "inside 20 s of the `pos`".
  - **`tiles` answers the viewport**, four entries, all `missing`.
  - **`skip` settles the ask** -- four skips, tally 1..4, and the globe went out.
  - **A refused tile is not asked for again.** After the four skips, the rate cap
    was waited out in full (65 s) and the same position re-hatched: **no second
    ask**. The positive control in the same run -- a different gap -- still
    produced one, so the silence was the flag, not a dead feature.
  - **An arrival clears its entry and redraws the map on its own.** With one ask
    outstanding, `tools/blepush.py` pushed the real tile: `[MAP] z13 4490/2852
    arrived, dropped from the list`, then the hatch was gone, the globe was out
    and the frame had repainted **with no `redraw` command sent**. A following
    `tiles` reported `ok`, so the file is readable at the path it landed on.
  - **The whole loop, on a dense tile, watched on the panel.** At a gap the card
    was missing two z13 tiles (23 KB and 322 KB), autosync asked, both were
    pushed as answers, and 5 s after the last one the map redrew itself into a
    real town: `2t 479w`, ink over the map area 3.37% -> 6.61%, globe out. No
    command was sent to make it happen. The 322 KB tile took 120 s, which the
    quiet timer rode out without expiring the ask.

    This is the check that caught both bugs above, and it caught them because it
    was watched **on the glass**. The gate answers every ask with `skip`, so it
    exercises the refusal path and never the arrival path -- a green gate said
    nothing about either.
  - **The globe draws and is not clipped** -- `CMD:SCREENSHOT` with an ask
    outstanding shows the ring, equator and meridian clear of the Bluetooth logo.
    At 14 px it reads as a crosshair-in-a-circle as much as a globe; legible and
    unambiguous against everything else in that row, but if it should look more
    like a globe, curving the meridian is the change.
  - **Transfer rate is the connection interval, again.** `tools/blepush.py` at a
    45 ms interval: 34,915 B in 13.1 s and 2,430 B in 0.9 s, both 2.6-2.7 kB/s.
    The phone app at 12.5 ms: 317,895 B in 34.6 s, **9.0 kB/s**. Same MTU (256,
    248 B per chunk) in every one of them, so the interval is the whole
    difference -- which is what `docs/optimization/03-ble-link.md` says and what
    the 2.4 -> 7.4 kB/s pair measured on 2026-08-06 already showed.
- **Verified on the host**: compiles clean (`pio run`, default env, 2026-08-07).
  260/260 tests green -- **which covers none of this change**: `MissingTilesStore`
  needs ArduinoJson and `PersistableStore`, neither of which the native tests
  link, and `MapActivity` has no host test at all. The suite says nothing else
  broke, not that this works.
  - Static RAM reads 17.6%, the same figure this doc recorded before the change.
    **Not a same-day A/B**: no baseline build of `develop` was measured, so this
    is "matches what was written down", not "measured unchanged". It is also the
    expected result either way -- `MapActivity` is heap-allocated, so its new
    members are not in `.bss`.
  - Device heap with the map screen up: **55.2-56.1 KB free** across five samples
    in the session log, at zoom rungs 0 and 1 with 1-2 tiles loaded.
- **Verified against the real phone app, 2026-08-07** -- the whole chain, with
  nothing standing in for anything. A tile under the rider's actual position was
  deleted off the card over WebDAV (`DELETE /explorink/base/13/4485/2843.tib`,
  204, then 404 to confirm), the map was reopened and the app connected:

  ```
  13:08:30.779  device wants 1 tiles, format 3, scope viewport, source is CDN
  13:08:30.970  list complete: 1 tiles of 1
  13:09:05.542  landed z13 4485/2843 (317895 bytes)
  13:09:05.557  fetch finished: done (1 sent, 0 skipped of 1)
  ```

  `scope viewport` is the app reading the `view` word and answering from `tiles`.
  The listing took **191 ms** -- one request, no paging. The tile came off the
  CDN at exactly the byte count the CDN serves, and the map redrew itself on the
  device.

  **9.0 kB/s** for that transfer (317,895 B in 34.6 s), against 2.6 kB/s for the
  same file pushed by `tools/blepush.py`. The difference is the connection
  interval and nothing else: the app asks for a high-priority link and Android
  gave it 10 units (12.5 ms), then handed it back to 24 units (30 ms) 180 ms
  after the fetch ended. That scoping works, and it is worth 3.5x.
- **Still not verified**:
  - **The quiet timer actually expiring.** The old flat budget was seen to expire
    (that is how it was found wrong), but nothing has yet gone 45 s silent with
    an ask open. What would settle it: start a push, kill the client mid-file,
    and watch the globe go out 45 s later with no further ask for that tile.
  - **Interleaved arrivals and skips** crossing each other inside one ask, and a
    tile arriving that the outstanding ask did not request.
  - **The rate cap under a moving rider**, where viewport resets come from real
    fixes rather than from `pos` commands.

### Its own screen, off the home menu -- not a map-menu item

It started as a third item in the map screen's CONFIRM menu, because the map
screen owns the BLE peripheral (`onEnter()`: `begin()` then `attach()`;
`onExit()`: `detach()` then `end()`) and that was the only place with a live
link to build on. That was the wrong reason to put it there. Filling coverage
gaps is preparation -- it happens at home, over a phone that has the tiles on
it, before a ride. Nobody stops mid-trail to sync map data.

So `TileSyncActivity` starts its own BLE, attaches its own
`MapTransferReceiver`, and carries its own `MapConsoleState` plus a BLE console
over it (the phone answers in the same ASCII: `missing` to read the list, `skip`
to give up on a tile). The map screen went back to being a map. Recording still
happens there -- `renderViewport()` calls `record()` on every hatched tile --
so it is record on the trail, fetch at home, and the two are never on screen
together.

**The device still cannot ask for a pre-trip cache.** Both paths above fill
squares the device already recorded as missing, which means the rider has
already been there and looked at a hatched hole. Nothing on this side requests
ground nobody has ridden: no bounding box, no corridor around a loaded route, no
"put Slovenia on the card before Friday". The feature that would cover a new
trip, and the four pieces it needs, is written down in the parent repo's
`docs/roadmap.md`, "Pre-trip caching".

What changed 2026-09-02 is the other half: the device can now be **told** about
such a batch and show it. The phone picks the area and owns the queue; the
device is handed a count. See "A batch the device never asked for" below.

The console state is deliberately **not** shared with the map's. Two screens are
never up at once, and sharing would put this screen's skip tally and the map's
zoom in one object for no reason.

### The grid: squares where the tiles are

The screen used to be a list, one row per tile: `z12 1105/711`, a status word
and a little bar. That names nothing a rider knows -- the coordinates are
internal, the order is the fetch order, and the list never says where on the map
the holes are.

So the tiles are drawn as the squares they are. A z11 parent frame holds four
z12 quadrant frames, each of those holds four z13 leaves -- the tile pyramid,
drawn (`TileSyncActivity::drawParent()`). North up and east right with no
transform: the slippy-tile row grows south and the column grows east, which is
already the screen's own axes.

**A square on screen means that tile is still missing.** A tile that arrives is
rubbed out, and its frames go with it once nothing inside them is left. The grid
empties as the sync runs. There is no "downloading" square and no "done" square,
so there is no legend: present means missing.

**It stays up when the run ends**, below the verdict rather than at the running
screen's fixed top (`drawGrid(int top)`). It used to be dropped on the reasoning
that a finished run is a result and not a live view, and that was wrong: on a run
the supplier could not fill, the squares still standing are exactly which ground
is still missing. Seen on hardware 2026-08-13 -- `Fetch finished  19 / 25
6 queued  524 kB` over an empty half-screen, with nothing to say which six.

A tile the supplier answered `skip` for stays drawn. Nothing arrived and the
device still does not have it.

**Outlines, never fills.** Filled squares were tried first and rendered from real
device coordinates -- 30 tiles hatched off an unbuilt area on hardware, read back
with `missing`, drawn by a host replica of the layout (never on the panel).
2026-08-13. Riders at
rungs 3-6 read z11, so a run collects whole missing z11 *parents*, and filling
those painted eight solid 128 px blocks: most of the panel black, a lot of ink
for a screen that redraws once per arrival, and the nesting buried underneath.
Filling an area says nothing its outline does not. The tile's own outline is
drawn thicker than the scaffolding frames around it (`leaf / 8`, floor 2 px), so
what is actually missing stays the strongest line on screen.

**Tile state is derived, not accounted for.** A second ledger kept in step with
the store is how the two drift apart, so each tile asks:

- the receiver's `Status::activeTile` says this tile is on the wire, and
  `received` over `total` is what the summary line reports
- the skip observer (`IMapSkipObserver`, called synchronously from
  `MapConsoleState::execute()`) says the phone gave up on it
- otherwise, gone from `MissingTilesStore` means it arrived -- `forget()` is the
  only thing that removes an entry, and only an arrival calls it
- still in the store means still waiting

The grid asks only the last question of that. Everything else draws the square.

What has to be remembered is the **set**, because the store shrinks as tiles
land. `rows_` is a snapshot taken when the sync starts, so the layout does not
reflow and squares vanish out of a picture that holds still. Heap-allocated
(~2.4 KB at the 200-entry cap) and freed in `onExit()`; this screen allocates no
`MapTileSource`, so it is still the cheaper of the two map-side screens.

`skip` needs a per-tile callback rather than the `MapSkipTally` snapshot: two
skips between two polls would leave a tile drawn forever.

### The viewport sits on the densest area

Missing tiles accumulate across rides, so a set can be a dense cluster plus one
square 40 km away. Drawn to true scale that would collapse the cluster to a dot.

`TileSyncActivity::chooseWindow()` therefore draws a window of at most 6 x 8 z11
parents, and anything outside it is not drawn at all. Inside the window the
geometry is true -- real relative positions, real nesting, no compression.

- Bounding box within the cap: the box **is** the window, so a run whose tiles
  sit in one parent gets that parent filling the screen.
- Wider than the cap: every occupied parent is tried as the top-left corner and
  the one catching the most tiles wins. A window whose corner holds nothing can
  always be slid onto one that does without losing a tile, so the best corner is
  among the occupied ones. That is O(n^2) -- 40,000 compares at the 200-entry
  cap, once per run.
- Then it **shrinks onto what it caught**. Without that step one distant outlier
  keeps the full 6 x 8 cap and three occupied parents get drawn tiny in the
  corner of a mostly empty grid.

The window is chosen once per run and never moves. A viewport that re-centred as
tiles landed would make squares jump under the rider's eyes.

Nothing is lost by the omission, because **the progress bar is the indicator**.
The grid answers "what is left, roughly where"; the bar and the summary line
answer how many, how fast and how long, and they count every tile of the run.
The count left outside is logged (`grid window at z11 ...`), not drawn.

Cell sizes, read off `gridRect()` against Lyra metrics on a 480x800 panel
(440 x 552 px drawable): the 6x8 cap gives a 68 px parent and a 17 px z13 leaf,
3x6 gives 92 / 23 px, and anything smaller hits `kMaxCellPx` at 128 / 32 px.
That cap matters -- without it a 1x1 window scales one parent to 440 px and its
leaves to 110 px each. Cell size is then rounded down to a multiple of 4 so
leaves land on whole pixels; otherwise frames do not meet.

The cost of the cap is that a small missing set draws a small island in a large
empty area. That is honest -- there is little missing -- but if it reads as
broken, the fix is scaffolding: draw the parent frame for every cell of the
window whether or not it holds anything, so squares vanish out of a stable grid
instead of a void. Not done, because "a square means a missing tile and nothing
else is drawn" is the simpler rule.

**Layout verified against real device data** (2026-08-13): 30 tiles hatched on
hardware off an unbuilt area, read back with `missing`, run through a host
replica of the layout. That is what caught the filled-block problem above.

**The screen itself was confirmed on the panel** the same day -- flashed, run
against a phone (19 of 25 tiles delivered, 6 refused), and judged by the
maintainer. No shot was archived: the panel was grabbed only after the rider had
left the screen.

Still open: the 6x8 window cap has never been exercised on hardware -- the real
run was 3x4. A set spanning more than six z11 parents east-west would settle it.

### Refresh cadence

A tile settling -- landed or skipped -- repaints the whole frame: a square
disappears and the bar moves.

Between arrivals the grid has nothing to say, so the live part of the screen is
the **summary line** -- bytes moved, rate, ETA. Rate-capped at
`kSummaryRefreshMs` (2 s) and repainted through `renderer.displayBufferWindow()`
over that one line, the same mechanism as the map's busy badge. Without it the
screen would hold completely still for the whole of a slow tile; per chunk would
spend the transfer refreshing instead of receiving.

BACK cancels. The device cannot stop the phone from its end -- the transfer
protocol's abort opcode (`0x03`) is a frame the *central* writes -- so the
cancel is `FETCH_CANCEL` on the command channel.

## A batch the device never asked for

**Written 2026-09-02. Compiles clean, host tests pass, nothing here has run on a
device.** Every claim below is read off the code. What a hardware pass has to
check is at the end of the section.

The phone is growing a pre-trip push: the rider picks a place, the app queues
every tile in a box around it and sends them over as many connections as it
takes (parent repo, `docs/send-tiles-plan.md`). That ground is on no list here,
so the sync screen has nothing to size itself from, and three gaps open.

### 1. `push <n>` -- the phone announcing a batch

`armRun()` reads `MISSING_TILES`, so for ground never ridden `rowCount_` is 0,
`onEnter()` takes the "nothing missing" branch and the screen sits in Finished
(`src/activities/map/TileSyncActivity.cpp`, the `rowCount_ == 0` branch of
`onEnter()`). Bytes still land -- `transfer_.attach()` runs before the run is
armed -- but every progress element is gated on `Phase::Running`. The rider
watches a screen saying there is nothing to do while 55 tiles stream in.

So the phone sends `push <n>` on the command channel **before its first begin
frame**:

```
> push 55
< OK
```

- Parsed in the shared grammar, so serial and BLE take it identically
  (`src/activities/map/MapCommandParser.cpp:319`, dispatched at `:457`).
- `n` is files, not tiles: a route or a style push costs the same wire time.
  Bounded at `kMaxPushCount` = 4096 (`MapCommandParser.cpp:29`). A 40 km box
  around Barcelona is 77 tiles (measured off the CDN index 2026-09-02,
  `docs/send-tiles-plan.md` in the parent repo) and the reactive list caps at
  200, so the bound is an order of magnitude past any real batch. Nothing is
  allocated from it -- it is only ever a denominator.
- `push 0` is rejected (`OutOfRange`). A batch of nothing is a phone-side bug,
  and answering `OK` to it would leave a run that can never move.
- **Sent once per connection**, before that connection's first begin frame --
  not once per batch. A link that drops takes the run with it: the screen goes
  back to Waiting, and when the phone comes back the sync screen is in Finished
  with `rowCount_` 0, so bytes arriving without a fresh `push` land dark again.
  The phone re-announces what it still owes; the device replaces the old total
  rather than adding to it, so nothing is double counted.
- The reply is `OK` and nothing else. A screen with no push observer answers
  `INFO push=unavailable` first (`MapCommandConsole.cpp:183`) -- the same
  distinction `fake=unavailable` and `pins=unavailable` make. The map screen is
  that case, deliberately.

**Security.** Write-only, and it reveals nothing: no position, no route, no
stored data. What it can do is make the sync screen show a run that never
arrives, which the existing 30 s stall verdict (`kStallVerdictMs`) ends by
itself. No new exposure over what the transfer channel already has (parent repo
`docs/TODO.md`, T-222). No extra release gating either: the whole map BLE
console only exists where `FREEINK_CAP_BLE_PERIPHERAL` is set, which is
`env:default` and `env:simulator` and neither release env (`platformio.ini`).

What the screen does with it (`TileSyncActivity.cpp:375`,
`startAnnouncedBatch()`):

- **Not running** -- the announcement *is* the run. Receiver counters and the
  skip tally are zeroed, the missing snapshot is dropped (`rowCount_ = 0`), and
  `announced_` becomes the count. Dropped rather than added to, because those
  squares are ground this batch says nothing about; the entries stay in
  `MISSING_TILES` and the next visit asks for them again.
- **Already running** -- `announced_ += n`. One run, one bar, one ETA. Nothing
  is re-armed, `startedMs_` least of all: the rate and the ETA are built on it.
- `armRun()` zeroes `announced_`, because a re-ask is a new run and the phone
  re-announces what it still owes on the next connection.

`runTotal()` = `rowCount_ + announced_` is what a run is measured against: the
finish condition (`TileSyncActivity.cpp:1342`), the bar's denominator (`:1294`)
and the ETA's remainder (`:1096`). `transferTotal()` stays the *display* total
and adds the freshness half of the visit.

**The observer flags, it does not paint.** `onPushAnnounced()`
(`TileSyncActivity.cpp:366`) runs inside the console's dispatch of `push`,
before the terminating `OK` -- and the phone sends its first begin frame off the
back of that `OK`. A repaint there is 500-1700 ms of e-ink in front of the
reply. Same pattern, same reason as `freshnessRedrawPending_`. `loop()` acts on
the flag (`:551`).

### 2. `INFO screen=sync|map` -- which screen is up

Both screens run the same `BlePositionServer` and the same `MapConsoleState`, so
nothing in the protocol told them apart. The phone has to know, because a long
batch over the **map** screen dies: that screen fires a post-arrival redraw on a
settle timer with no check on whether bytes are moving, so the timer armed by
one arrival expires mid-flight of the next (parent repo,
`docs/ble-map-transfer-protocol.md`, "The hard half"). Every city tile is well
over the threshold that was measured at.

`info` now carries one more line (`MapCommandConsole.cpp:468`):

```
INFO screen=sync
INFO screen=map
```

A setter, not a global: each screen builds its own `MapConsoleState`, so the
state that answers a command is by construction the state of the screen that is
up. `TileSyncActivity.cpp:141` installs `"sync"`, `MapActivity.cpp:2140`
installs `"map"`.

**Omitted when nothing set it**, exactly like `tile_fmt`. A phone must read a
missing `screen=` as "this firmware cannot say" -- which an older build
genuinely is -- and never as either screen.

### 2b. `INFO panel=` -- which panel the board draws on

One more `info` line on a build with the wallet, for the phone's wallet import,
not for tiles: `INFO panel=t5s3,960,540,120,64800`. Omitted with no wallet.
`wallet-viewer.md`, "The board says its panel (T-185)", has the field and the
reason.

### 3. What the panel says while a batch runs

A reactive sync moves 6 kB to 75 kB tiles. A city tile is 258 kB on average and
1173 kB at worst (measured off the CDN 2026-09-02), which is 30 s to 130 s of
wire time for **one file**. Three things were missing, and two of them help the
sync that already existed.

**The file on the wire.** `formatActiveFile()` (`TileSyncActivity.cpp:1116`)
draws the active tile's coordinate and its own byte progress on a second line
under the run's summary:

```
12 / 55   3.1 MB  8.9 kB/s  31m 10s left
z13 4144/3059   512 kB / 966 kB
```

Nothing new is measured -- `MapTransferReceiver::Status` already carried
`activeTile` and the in-flight file's `received`/`total`. A non-tile push (a
route, a style) parses no coordinate and gets the byte counts alone.

**Which stage that file is in.** The CRC is read back off the card after the
last chunk rather than accumulated from the arriving chunks
(`MapTransferReceiver.h`, "Write to .part, rename at the end"), so a megabyte
tile ends with a real pause in which not one byte moves. A panel that says
`512 kB / 966 kB` and then goes quiet reads exactly like a dead link.

So the receiver publishes one new flag, `Status::verifying`
(`MapTransferReceiver.h:157`), true from the last chunk being written until the
rename lands (`MapTransferReceiver.cpp:406`, cleared at `:452` and `:506`).
The line then reads `z13 4144/3059  966 kB  verifying`.

**It is published on its own, not derived from `received == total`.** The
publish that would carry that equality is the one at the end of the completing
frame, and that does not run until the whole verify pass is over. The activity
task's last view during the pause is the *previous* chunk's, one payload short
of the total, with nothing in it to read. So the completion path publishes once
extra, right where the pass starts (`MapTransferReceiver.cpp:406`).

**Leaving cancels.** Back calls `onExit()`, which detaches the receiver and ends
the BLE server, so the file in flight dies and the phone sees the link drop.
Nothing on the panel said so. Two standing lines at the bottom of the screen,
while and only while a run is going (`TileSyncActivity.cpp:1311`):

```
Leaving cancels this transfer.
The phone continues next time.
```

The second line is the half that matters: the queue is on the phone, so a
cancelled batch resumes at the next pending file on the next connection. Two
lines because one runs off the right edge at this size -- the same measurement
the not-built verdict is split for.

**Repaint cost.** The per-file line is drawn in the same rate-capped
`displayBufferWindow()` block as the summary, not on its own
(`TileSyncActivity.cpp:1426`): two windows would be two waveform passes for one
update. `summaryRect()` is two lines tall for exactly this. The
`activeTileValid` gate on that block was dropped, so a route or style push now
gets a live line too, instead of a screen that holds still for the whole of one.

`gridRect()` reserves the extra line at the top and the two warning lines at the
bottom **in every phase**, so the grid does not reflow when a transfer starts or
a warning appears.

### The grid of an announced batch

`push <n>` gives a count and no coordinates -- the phone is sending ground the
device never drew and therefore never recorded, so there is no missing-tile list
behind it and nothing to place on a map **before the first file's own BEGIN
frame arrives**. See "Live geography for a burst" below for what happens once
one does.

So `drawAnnouncedGrid()` (`TileSyncActivity.cpp:1054`) draws the count: one
square per file still to come, in the squarest layout that fits, rubbed out from
the end as files land. Same mark as a missing tile's square, because it means
the same thing -- not on the card yet -- and one screen should read the same
either way. The layout is fixed by the run's total and never reflows.

- A skipped file's square stays drawn. The device still does not have it, same
  rule the real grid follows.
- Below `kMinAnnouncedCellPx` (8 px) no grid is drawn at all. A smear of grit is
  a worse toy and no better instrument; the bar is the number anyway.
- A run that has **both** -- a missing-tile fetch the phone announced more files
  into -- keeps the true geographic grid from the start, and the announced files
  are counted by the bar. `drawGrid()` only reaches the announced path when
  `interestCount() == 0` (`TileSyncActivity.cpp:1114`) -- no real geography known
  yet, from any source.

### Live geography for a burst

Added 2026-09-06, after a burst-only run shipped with nothing but the
placeholder above for its whole duration and read as "a dumb list of squares"
next to the real grid's nested z11/z12/z13 frames.

**The phone never says which tiles are in a batch, but each file says which
tile it is.** `push <n>` carries only a count (see above), but the transfer
channel's own BEGIN frame for each file names a real `z/col/row`
(`MapTransferReceiver::Status::activeTile`) -- the same field
`formatActiveFile()` already reads for the per-file status line. That is real
geography the device learns for free, one file at a time, with no new wire
message and no extra round trip.

`trackPushTiles()` (`TileSyncActivity.cpp:862`, called from `loop()`) watches
`activeTile` each tick. A coordinate this run has not seen before -- not
already in `rows_` (a normal fetch tile), not already in `pushRows_` (an
earlier BEGIN this run) -- gets appended to `pushRows_` and drawn by
`drawParent()` with **the exact same frame** a missing or stale tile gets. No
new visual language: a push tile is something the device wants, exactly like a
missing tile, just discovered opportunistically instead of upfront.

The window has no snapshot to place itself against on a pure burst, so
`choosePushWindow()` (`TileSyncActivity.cpp:843`) seeds it centred on the first
tile discovered, at the same `kMaxWindowCols` x `kMaxWindowRows` size
`chooseWindow()` would use for a real snapshot. Chosen once and guarded by
`windowChosen_` -- a run that already had real interest at `armRun()` time (a
fetch a phone pushes more files into) keeps that window; only a run that starts
with nothing known lets the first push tile choose one.

**The two grids read oppositely, and that is not a bug.** A fetch's grid
shrinks: every tile was known at the start, and squares vanish as they land. A
burst's live grid grows: nothing is known until it is discovered, so squares
accumulate as files are revealed, capped at `kMaxPushRows` (128, ~1.75 KB, heap,
allocated only once a push is actually seen and freed in `onExit()`) and never
removed for the rest of the run. Past the cap a file still downloads
normally -- only the grid stops adding new squares for it; the bar
(`runTotal()`/`announced_`) is unaffected either way.

**Verified two ways.** Hardware: a LilyGo T5 S3 Pro (cherry-picked onto
`release/lilygo-t5-s3-pro`, no X4/X4 Pro available this session), pin
commands and the burst grid both confirmed working. Simulator: `env:simulator`
builds clean now that T-267 (the missing `updateSequence()` stub) was fixed
elsewhere the same day -- `tools/sim_push_test.py`, 43/43 checks, and the
`06-batch-*-partial.bmp` / `02-first-file.bmp` screenshots show exactly the
designed transition: a flat placeholder count before the first file's BEGIN
frame, real nested z11/z12/z13 frames from the instant after.

### Verified vs assumed (the announced batch)

**Read off the code, compiled, host-tested:**

- The grammar: `push 55` parses, `push 0` / `push 4097` / `push` / `push 12 13`
  / `push fifty` are rejected with the right reason
  (`test/map_command_parser/MapCommandParserTest.cpp`).
- `push` reaches the observer **before** the `OK`, and answers
  `INFO push=unavailable` with no observer.
- `info` carries `screen=sync` / `screen=map` when set and omits the line when
  not.
- `info`'s `chunk_payload` is the contract's `min(mtu - 3, 512) - 5`, checked at
  MTU 23 / 256 / 517.
- The whole firmware builds clean for `env:default` and `env:simulator`, no new
  warnings; 424 host tests pass.

**Verified on the desktop simulator, 2026-09-02** -- real firmware built native,
a scripted keypress to this screen, real `.tib` tiles pushed over the simulator's
BLE socket. `tools/sim_push_test.py` in the parent repo, 43/43 checks:

- A batch announced by a client, the screen entering `Phase::Running` with an
  **empty missing list**, files landing, and the run finishing at
  `done + skipped >= n`.
- Every file answered `OK <bytes> <crc32hex>` with the CRC equal to the sender's
  own `zlib.crc32`, landing byte-identical on the card with no `.part` left.
- `screen=sync` from this screen and `screen=map` from the map screen, from a
  running build rather than from a unit test's setter.
- A `push` arriving in the **same activity tick** as the subscription survives.

**Two defects it found, in code that had never executed.** Both are fixed; they
are recorded because the class of mistake repeats:

- **`trackPhone()` finished the run it had just been given.** It tested
  `rowCount_ > 0`, and an announced batch has no rows -- so a client that
  subscribed and announced inside one tick got `Phase::Finished` and a screen
  saying "nothing missing" for the whole transfer. The exact symptom `push`
  exists to remove. On hardware the window is *wider*: `startAnnouncedBatch()`
  repaints inside that tick and an e-ink pass is 500-1700 ms.
- **`info` reported `chunk_payload` as `mtu - 8`**, the BUG-103 formula: 509 at
  MTU 517, which builds a 514-byte frame over the 512-byte attribute cap. It was
  a log curiosity until `push` made `info` a pre-trip sender's whole briefing,
  because such a sender never receives a `NEED_TILES` to read `fmt` from.

**Verified on a device, 2026-09-02** -- a LilyGo T5 S3 Pro, this branch merged
onto `release/lilygo-t5-s3-pro` and flashed, an ExplorInk GPS phone over real
Bluetooth:

- **`push <n>` reaches the screen.** The phone announced 33 squares of pre-trip
  ground and the panel read `0 / 33`, so the run sized itself to the announcement
  with an empty missing list behind it. That is the whole point of the command.
- **`INFO screen=` answers over the C3's own radio.** Implicit, and corroborated.
  The app refuses to start a batch unless `info` says `sync`, and the batch
  started. The corroboration matters because `TileFetcher.pushTiles()` has a
  second caller -- the freshness check (`android` `BridgeService.kt:1043`) -- and
  both log the same line. The squares that went out were `z11 1125/695`,
  `1126/694` and their z12/z13 children, which is the queued zone and nothing the
  device could have reported as held: its card read empty that run, and the
  freshness path can only push what the device says it holds.
- **The link negotiates MTU 256 on this board**, not the 517 a phone-to-phone or
  bridged link reaches -- so 248 payload bytes per chunk, which is the regime the
  7.9 kB/s figure was measured in. A laptop Bluetooth adapter in front of the
  simulator reaches 517 and flatters the number; do not quote a bridged rate as
  the device's.

  Measured from the phone's side: `onConfigureMTU(..., 256, 0)` after the app
  asked for 517. The firmware's own `MTU now` line was **not** captured that run
  -- the serial capture was open on the phone's port, not the board's -- so this
  is the negotiated value on that link, not proof of the board's ceiling. One
  run.

**Still not verified -- every transfer was refused `ERR mkdir failed`.** Not the
card: read on the laptop afterwards it is `vfat`, mounted read-write, 2.2 MB used
of 30 GB, and it already carries `base/12/2242` and `base/13/4485` with tiles in
them, so this firmware has created directories on this card before. Tracked as
BUG-037 in the parent repo. So nothing was ever written:



- The **ink**. The simulator draws the real framebuffer at 480x800, so the
  geometry questions have screenshots to answer them (the announced grid at 4 and
  at 77 squares, the two warning lines inside the panel width, the per-file
  line). What it cannot show is how any of it reads on e-ink after a waveform
  pass, and the per-file line sits close enough to the progress bar that the
  spacing is worth a look on glass.
- `Status::verifying` appearing at all, and for how long on a megabyte file. The
  simulated card is a laptop filesystem, so the whole close, CRC read-back and
  rename finished inside 75 ms; the stage cannot earn its keep in that rig.
- Whether a megabyte-class tile survives the link at all. The largest file ever
  pushed over a real radio is 396,014 B (measured 2026-08-09). Everything above
  is pointless if that fails, and it is the first thing a hardware pass should
  do. The simulator's socket moved 726,423 B in 75 ms, which proves the code
  path and nothing about the radio.
- The 30 s stall verdict against a tile that takes 130 s. It re-stamps on byte
  movement, so it should be fine, and that branch has never seen a file this
  size on a real card.

## Getting the file itself off the device

**Not reachable via WebDAV / the WiFi file manager.** `WebDAVHandler::isProtectedPath()`
rejects any path with a segment starting with `.`, `/.crosspoint/...`
included (`src/network/WebDAVHandler.cpp:774-782`) -- verified by reading
the guard, not tested against a live server. So the raw
`missing_tiles.json` still needs an SD card pull, the same channel already
used for a full base-map preload (`docs/roadmap.md`, "three channels"). The
`missing` command above is the over-the-air path and does not need the file.

## Verified vs assumed

### Making gaps on purpose

One serial session, port held open -- the device is on `/dev/ttyACM1` whenever a
phone occupies ACM0. `CMD:GOTO_MAP` first: the map console only answers while the
map screen is up. Then `zoom <rung>` and `pos <lat> <lon>` per gap, about 5 s
apart so each viewport reset finishes before the next.

Rung 1 hatches z13, rung 2 hatches z12, rung 4 hatches z11 -- one run at each
gives a set with all three levels, which is what the sync screen's nesting needs
to be worth looking at. Pick ground outside every bbox in the parent repo's
`mapbuilder/builds.json`, or the tiles are simply there and nothing hatches.

Read it back with `missing [<offset>]`, 20 entries per page.

The first port open can reset the device. A command sent into a boot is lost, so
send it again once the log settles.


- **Verified on hardware, over USB serial (2026-08-06, build
  `develop-41e1a6e3`).** Gaps were made on purpose by sending `pos` to empty
  country at three zoom steps, then reading the list back:
  - `INFO tile_fmt=2` in `info`.
  - Recording works across viewport resets and across LODs: 7 entries after
    three resets, 29 after thirteen.
  - **Priority order is what it claims.** With 7 entries the reply was 4x z12
    (regional) first, then z11 (overview), then 2x z13 (detail) -- and inside
    z12, all at count 1, ascending by col then row, which is the total-order
    tiebreak doing its job.
  - **Count-descending inside a tier**: after a tile was hatched twice,
    `missing_13_4496_2826=2` sorted ahead of every count-1 z13 entry.
  - **Paging**: at 29 entries, page 0 printed exactly 20 and answered
    `missing_next=20`; `missing 20` printed the remaining 9 and
    `missing_next=done`. Order held across the page boundary.
  - **An offset past the end** answers `missing_total=29`,
    `missing_offset=20`, `missing_next=done`, `OK` -- an empty page, not an
    error, which is what makes a paging loop's last request harmless.
- **Verified on the host**: the `unavailable` case, page-0-only ordering, the
  `skip` verb, its tally and its per-tile observer, the priority policy in isolation and the tile-path
  parse (`test/map_command_parser/MapCommandParserTest.cpp`,
  `test/missing_tile_priority/MissingTilePriorityTest.cpp`,
  `test/map_tile_path/MapTilePathTest.cpp`; 247 tests green across the whole
  suite, 2026-08-06).
- **Verified**: compiles clean (`pio run`, default env, 2026-08-05); RAM cost
  is 200 x `sizeof(MissingTileHit)` (~16 bytes with padding) plus
  `std::vector` overhead, well inside headroom (build reported 17.6% DRAM
  used overall). Read off the code, not measured on hardware: the
  `isProtectedPath` block above, and the throttle's actual behaviour on a
  real ride.
- **Verified end to end on hardware, 2026-08-06** (build `develop-d02a5faf`,
  format v3, tiles served by the live CDN and pushed by the phone over BLE):
  - The whole chain ran: `NEED_TILES 10 fmt 3` out, the list paged back, the
    phone fetched from `tiles.trailink-app.com/v3/` over LTE, and **5 tiles
    landed with their CRC verified** -- 322 kB in 43 s. The other 5 came back
    `skip ... nosource` because the CDN genuinely does not hold them, and each
    arrival cleared its own entry from the store.
  - **The connection interval is the transfer's ceiling, and the phone can move
    it.** Logged on the device: connected at 24 units (30 ms), then 12 units
    (15 ms) one second later when the app asked for a high-priority link, then
    back to 30 ms in the same second the fetch ended. Throughput went from
    **2.4 kB/s to 7.4 kB/s** -- 3.1x, and the MTU (256, 248 B per chunk) had not
    changed between the two runs. The scoping works: the fast interval is held
    for the fetch and no longer.
  - The panel's own numbers were wrong twice before they were right, both times
    caught by looking at the screen rather than the code -- see "What the panel
    shows" below.
- **Still not verified**:
  - A page of 20 `missing` replies over BLE. This run's list was 10, so the
    indication burst was never near the page size. `tools/blereplay.py` in the
    parent repo, against a card carrying a 29-entry list, settles it;
    `kMissingPageSize` is the knob if a page stalls the map activity's `loop()`
    for too long.
  - A transfer interrupted mid-file by a real link drop.
  - **The SD write.** `flushIfDirty()` runs on a 10-minute timer or on leaving
    the screen, and no `missing_tiles.json` has ever been read back off a card to
    confirm what landed in it.

## What the panel shows, and two mistakes it took to get there

Both were numbers that were **true and still misleading**, which is the failure
mode worth remembering here:

1. **A stray percentage under the list.** `BaseTheme::drawProgressBar` always
   writes a centred percentage 15 px below its bar -- right for the single large
   bar it was written for (`FontDownloadActivity`), wrong for a list. Ten
   6-pixel row bars produced ten labels, each landing on the next row's text and
   each erased by the next row's fill, leaving one number under the list that
   read as overall progress and was actually the last row's state. It sat at 0%
   for a whole run. The rows are gone entirely now (see "The grid" above), so
   the one bar the screen draws is the only one that writes a percentage.
2. **A full bar on a run that transferred nothing.** The overall bar counted
   *settled* tiles, and a tile the supplier does not have settles the run -- so
   0 landed of 5 read as 100%. It counts arrivals now, and the unavailable count
   is stated in the line above where it cannot be read as progress. Measured
   after the fix: `Fetch finished 0 / 5   5 not available   0 B`, bar at 0%.

Also: a tile the supplier lacks is shown as **"not available"**, not "skipped".
The wire verb stays `skip` -- that is the protocol -- but from the rider's side
nothing was skipped, and "skipped" reads as a choice somebody made.

## One queue on the sync screen, missing tiles first (2026-08-11)

**Measured on hardware, and it was broken.** The sync screen used to send both of
its asks at once -- `CHECK_TILES` (is what I hold still current?) and `NEED_TILES`
(here is what I do not have) -- 15 ms apart. The phone answers each with a command
on the same channel, so two conversations ran at once, and a reply listing on this
channel ends with a plain `OK`. Each conversation could therefore be ended by the
other's terminator.

What that looked like on the wire (serial capture, 2026-08-11):

```
[786768] [MAPBLE] rx: have      <- freshness conversation opens
[786888] [MAPBLE] rx: missing   <- fetch conversation opens, `have` still open
[788200] [MAPBLE] rx: checked 0
```

and on the phone, in the same second: `device wants 20 tiles`, then
`list complete: 0 tiles of 20`, then `fetch finished: done (0 sent, 0 skipped)`.

The device asked for 20 tiles and was told nothing. Worse than nothing: with no
arrivals and **no `skip` lines**, nothing could move a row, so all 20 sat at
`waiting` for as long as the rider cared to watch. That is the reported symptom --
"I open sync tiles, everything says waiting, nothing happens, I don't understand
what it is doing."

Three changes, all in `TileSyncActivity`:

- **One ask at a time, missing tiles first.** `askForTiles()` goes out alone;
  `askAboutFreshness()` is held until the fetch settles (`updateProgress`) or
  until there is nothing to fetch. Missing first because a square the rider has
  no map for beats one they have an older copy of.
- **A stall verdict.** `kStallVerdictMs` (30 s, matching the transfer channel's own
  stalled-transfer reclaim) with nothing in flight and nothing settling ends the
  run with `STR_TILE_SYNC_NO_ANSWER` instead of leaving rows in limbo.
  **Measured on hardware 2026-08-12** with a deliberately silent central
  (`tools/blefakephone.py --no-tiles`, which subscribes and ignores the ask):
  `asked for 17 tiles` at 2306767 ms, `no answer for 30000 ms, 0 landed,
  0 skipped` at 2336771 ms -- 30,004 ms -- and the panel read *Phone sent nothing
  / 0 / 17  0 B*. The freshness ask followed the verdict, so the queue's second
  half is released by a stall as well as by a normal finish. The
  protocol has no "I am done" from the phone and cannot usefully have one -- a
  phone out of range would not send it either -- so silence is the only signal
  there is, and a screen that reads silence as work is a screen that lies.
- **The same verdict for an active-but-silent transfer.** The stall verdict
  above is gated on `!transfer.active`
  (`src/activities/map/TileSyncActivity.cpp:742`), which misses the case a
  phone ANR mid-file: the app freezes with the GATT link still held, so
  `active` never goes back to false and bytes stop moving. The transfer
  channel itself only reclaims a stalled transfer on the *next* `begin`
  (`src/activities/map/MapTransferReceiver.cpp:174-183`), which never arrives
  while the phone is wedged -- so before this fix the bar froze forever, Back
  the only way out. `updateProgress()` now tracks `transfer.received` and the
  time it last changed (`lastReceivedBytes_`, `lastProgressMs_`,
  `src/activities/map/TileSyncActivity.cpp:753-780`); no movement for
  `kStallVerdictMs` while `transfer.active` is still true ends the run with
  the same `STR_TILE_SYNC_NO_ANSWER` verdict. Same pattern
  `MapActivity::expireAutoSync()` uses for auto-sync
  (`src/activities/map/MapActivity.cpp:870-894`), against the same 30 s
  budget so both paths agree on how long silence gets to look like work. The
  active false->true transition always counts as progress
  (`transferWasActive_`), because `received` resets to 0 on every `begin`
  (`src/activities/map/MapTransferReceiver.cpp:216`) and can coincide with the
  previous file's last-seen count. **Read off the code, not yet measured on
  hardware** -- reproducing an app-side ANR needs a deliberately-hung fake
  phone, which `tools/blefakephone.py` does not do today (it can go silent,
  not wedge mid-chunk with the link held).
- **`queued`, not `not available`.** A square the supplier does not have is
  written down and asked for again -- the list is persisted (`missing_tiles.json`)
  and survives a reboot. The run states it once, in `STR_TILE_SYNC_NOT_BUILT`:
  *Not on the server yet. The request is saved and asked for again.* It does not
  claim anyone was told to build it: nothing reports these gaps upstream today,
  the map server being static files with no API
  (`../../docs/tile-index-spec.md`).

### A phone that turns up after the run gets asked

`trackPhone()` used to return immediately on `Phase::Finished`, so a screen that
had finished ignored every later subscribe. The rider who watches a run end with
nothing, *then* connects their phone, got no ask, no message, and nothing on the
panel to say the screen had stopped listening. Found on hardware 2026-08-11 while
setting up the stall-verdict test: a central subscribed to a finished screen
(`[BLEPOS] command channel subscribed`) and the screen never reacted -- no
`phone subscribed, asking` line at all.

A finished run now re-arms on a subscribe: `armRun()` re-snapshots the list and
zeroes everything a run reports, then the ask goes out again. Bounded by connect
events rather than polling -- it only fires on a false-to-true transition, so a
phone that stays connected cannot make it loop.

**Measured on hardware 2026-08-12**, by bouncing the phone's Bluetooth against a
finished screen: `command channel subscribed` at 86184 ms, then
`phone arrived after the run, asking again (0 tiles)` at 86189 ms, then the
freshness ask again -- which is also the proof that `armRun()` cleared
`freshnessAsked_`, since `askAboutFreshness()` returns early otherwise. Before the
fix the same subscribe produced no log line at all.

**Open:** the re-arm with a *non-empty* list, i.e. `askForTiles()` going out a
second time and `MapTransferReceiver::resetCounters()` actually zeroing the first
run's arrivals. The list was empty at test time, so that branch did not run. What
would settle it: a device with hatched squares, a finished run, then a phone
arriving.

`armRun()` exists because a second run on one visit needs the same starting state
a fresh entry has, and one of those pieces is easy to miss:
`MapTransferReceiver`'s counters are "since the screen opened", so without
`resetCounters()` the second run would start with the first one's arrivals already
on the board. That reset refuses while a transfer is in flight, and takes the same
critical section the publish path uses.

### The finished screen is a result, not a list

The row list is what a rider watches while a fetch works, and it is irrelevant the
moment it stops -- the maintainer's words, watching a real run. A finished run
therefore draws no list and no bar: the verdict at UI_12, the numbers under it, and
when squares were queued, the reason as the biggest thing on the screen. That is
the one question the screen exists to answer.

Two lines rather than one for the queued sentence, because the single-line version
ran off the right edge at that size -- measured on the panel, cut mid-word after
about 48 characters.

The phone side enforces the same rule independently -- a second ask arriving
mid-conversation is deferred, not answered (`android/README.md`). Both ends need
it: an older device build still fires both asks.

## Distance from the last fix decides what goes out first (2026-08-11)

Inside a LOD tier the order was hit count, so a square hatched forty times on last
week's ride outranked the one the rider is riding into now. A fetch is routinely
cut short -- the rider leaves, the battery goes, the phone walks out of range -- so
the first minute has to spend itself near the rider.

`MissingTileAnchor` (`../src/MissingTilePriority.h`) carries the last known fix in
tile coordinates, one pair per tier, and the comparator's keys are now: tier,
distance, hit count, col/row. Distance is Manhattan in whole tiles -- a coarse
bucket, not a measurement, computed in integers because this runs inside a sort
comparator on a core with no hardware floating point.

- The anchor comes from `SETTINGS.mapHasLastFix`, i.e. the **persisted** fix, not a
  live one (`../src/activities/map/MapMissingAnchor.h`). The sync screen has no
  viewport and is normally used at home with the GPS off; the persisted fix is the
  best available statement of where the rider is, and it survives a power cycle.
- No fix ever taken means `valid == false` and the old order stands, unchanged.
- **The same anchor must reach the console source.** `missing` re-sorts the store
  when the phone starts paging (`MapCommandConsole`, offset 0), while this screen
  drew its rows from its own snapshot. Two different orders would label rows for
  tiles the phone was never told about, and every arrival would tick the wrong
  row. `MissingTilesConsoleSource::setAnchor()` is that wiring.

Verified: 12 native tests in `test/missing_tile_priority` (near-beats-far,
tier-still-first, ties still fall through to count then col/row, no-fix
unchanged, order still total). **Not yet measured on hardware** -- what a real
list looks like once sorted around a real last fix.
