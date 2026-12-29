# Find a place: jump the map to a name

Map menu, `Find a place`: type a name, pick a row, the map goes there. Works on
a board with keys only, with no phone and with no fix (T-2160).

**It is not routing.** It moves the viewport and nothing else. No path is
computed, nothing is followed, and the device still never says whether you are
going the right way.

**Status 2026-12-29: walked on an X4 Classic, an X3 and a T5 S3 Pro. The X4 Pro
build was never run. On the X3 with a full card and nine name lists a search takes
6 to 7 s.** Results and what is open are at the bottom.

## Decided: the search runs on the device, over files on the card

Two choices were open: search on the device, or on the phone, which has a real
keyboard and would only send a coordinate.

**Device.** A search that needs a phone is one more dependency to remove later,
and the riders who asked for this hold a reader with keys.

**The first version had no file of its own, and that was wrong.** It read names
out of downloaded tiles only. A town whose map is not on the card was not found,
and that is the town a rider searches for. Since 2026-12-29 there are **name
lists** too (T-2161).

## Name lists: a place without its map

`names/7/<col>/<row>.tin`, one z7 cell, some 200 x 200 km. City, town, village and
city district with position and rank. Written by `name_file.py` in the tile
generator, which holds the format. Read by `MapNameListReader`.

- **One read, front to back.** A record carries its name right behind its position.
  There is no pool to jump into.
- **Its names go on the result list before the checksum is known**, because that
  comes last. The hits from before the file are kept aside and put back when it
  fails.
- **A good list makes the z11 tiles under it needless**, so the walk skips them.
  Which tiles, the list's header says and not its path: a list lying under the
  wrong name would hide the towns of a cell it does not hold. z12 is still read,
  because hamlets are not in a list.
- **One place in a list and in a tile is one row.** A tile and a list were not made on
  one day and a mapper moves a node (160 m for Žlkovce), so between the two a
  settlement of one name and rank within 1,000 Mercator metres is the same one.
  Inside one kind of file it is not: the nine lists hold nine such pairs.

The nine cells around Bratislava hold 39,919 names in 811 kB: 45.1 to 50.7 N,
14.1 to 22.5 E. **Not yet:** the server does not build them and the app does
not bring them. Today they get on a card by hand.

A jump to such a place shows hatch and `No map data here yet`, until the phone has
brought the map ("The map of the place comes at once").

## Names in tiles

Every tile carries its place names in a layer of its own (layer 4). A reader
reaches it through the tile's directory and never touches the roads. So a card
with no list on it can be searched too.

Measured on the local tile mirror, 2026-12-28, with the tile generator's reader:

| level | tiles | place names, bytes | what it adds |
|---|---|---|---|
| z11 | 110 | 14.6 kB | city, town, village |
| z12 | 355 | 31.3 kB | hamlets, city districts |
| z13 | 1,167 | 23.4 kB | 0 names that z12 does not have |

So z13 is read only where the card has no z12 tile over it. That is what a card
looks like when the map was only ever used at the closest zoom.

## What is searched

1. **Settlements**, from the name lists and the tiles.
2. **Landmarks and useful places**, from the point shards. Skipped when the
   point layer is switched off in Settings.

**Transport is left out.** A stop is named after its town: the first version
answered "pezin" with Pezinok and fifteen bus stops. `Useful places` is where a
rider looks for a stop.

**Streets are not searched.** Their names are in z13 only (layer 8), so finding
one means opening every z13 tile on the card.

**What is still not found:** a settlement outside every name list, and outside the
downloaded map a hamlet, a landmark or a useful place. The screen says
`Not on this card`, never that the place does not exist, and says what was
searched. Asking the phone for these is planned (T-2161 in the parent repo).

## Matching

Both the query and the name go through `MapNameFold::fold()`: lower case, no
diacritics, every separator one space. `zilina` finds `Žilina`, `sulov hrad`
finds `Súľov-Hradná`. Latin scripts and Cyrillic case; other scripts list but
cannot be typed.

Order of the rows, first difference decides:

1. how the name matches: whole, start, start of a word, inside a word
2. what it is: city, town, village, hamlet or district, landmark, useful place,
   then guideposts and localities, which only repeat other names
3. distance from the rider, when there is a position
4. the alphabet

Sixteen rows at most. When more matched, the header says to type more letters.

The tile gives a hamlet and a city district the same rank, so the row says
`Hamlet or district`. It cannot tell them apart.

## Two passes, so a corrupt file offers nothing

A layer's checksum is known only after the layer was read to its end. A search
that offered names on the way would list a town out of a corrupt tile, at a
corrupt position. So the first pass only asks whether anything matches, and the
few files that say yes are read a second time, after they passed.

A point shard is big, so it works the same way with less reading
(`MapNamePoolScan`, since 2026-12-29):

1. The whole file goes by once, front to back, one buffer a step. That gives the
   checksum, and the name pool is searched as one text while it passes. The pool
   has no separators, so this may report too much. It never misses a name.
2. Only the names it let through are read one by one and compared properly.

**The pool is not read in record order.** A repeated name is stored once and later
records point back at it, so record order jumps over the card.

**Records and names come from one handle.** The phone may replace a shard in the
middle of a search. The open handle keeps the old file; a second handle, opened by
path later, would read the new file at old offsets and put a right name on a wrong
place. `AShardReplacedWhileItIsReadDoesNotMixTheTwo` holds it.

## The screen sits on top of the map

`PlaceSearchActivity` is pushed over `MapActivity`, not put in its place, so the
Bluetooth link and the last fix survive. The price: `MapActivity::loop()` does
not run while the search is up. No fix is drawn and no console command is
answered until the map is back.

`Activity::loopWhileCovered()` exists for the part that cannot wait. The map
uses it to keep a tile transfer answered and to take each arrived tile off the
missing list. The device also does not go to sleep over an open list while the
map's radio runs: `ActivityManager::preventAutoSleep()` asks the covered screens
too.

The search runs in 40 ms slices from `loop()`, so Back works while it reads. A
shard is walked in steps of one read or four names, so it cannot overrun a slice.
The longest single step left is the list of one z12 column, up to 19 files on our
mirror, not measured on a board. The search block is freed before the keyboard
opens. The
loop task outranks the render task, so the pause after each slice is the only
time the `Searching` frame gets.
Back from the list goes to the keyboard with the name still in it. Back from the
keyboard goes to the map.

A pick enters Observe, the same as `View on map`, and rings the place. The
existing Observe rule comes with it, the phone link goes down until `Follow mode`
(`map-observation-mode.md`), with the exception below.

### The map of the place comes at once

**An overview first.** The place opens at the rider's rung, or at the next one out
whose tile the card has, or at the next one in (`MapActivity::stepForPlace()`). So a
place whose name came from a tile shows at once. With no tile on the card, which is
what a place out of a name list can be, it opens at the closest z11 rung, 12 m/px.
That is one to four tiles of some 40 to 90 kB, where a close rung is four of half a
megabyte. The rung belongs to this view only: it is never saved, the rider's own is
back with `Follow mode`, and with any other thing to look at (a pin, a `View on map`).
Decided by the maintainer, 2026-12-29, on the numbers in the table below.

**Detail comes when the rider zooms in.** A zoom or a pan at the place onto tiles the
card lacks starts the same fetch again, bounds included. A zoom onto a level with
gaps drops the ask for the one before; onto a level the card has, the phone goes on
sending the other. A detailed rung still takes minutes over Bluetooth.

With `Auto sync` on, the radio stays up after a jump until the place has its map
(`MapPlaceFetch.h`, and `servicePlaceFetch()` in `MapActivity.cpp`):

1. The first frame says which tiles are missing. The device asks for them at once: a
   jump clears the one-minute cap and drops an ask still open for the old screen. A
   tile the phone has already refused keeps its waiting time.
2. When they are all here it asks for the points around the **place** (`NEED_POINTS`
   with `MapConsoleState::setPointsCentre()`). Only with `Useful places` on and the
   freshness mode at `Live`, the two settings that already govern points.
3. The radio goes down.

**What it tells a stranger.** While the radio is up, whoever is connected can ask which
tiles and point shards are on the screen, and here that is the place the rider looked
up, to a few kilometres. The same reach as in Follow, where it is the rider's own
position (T-222 in the parent repo).

**It gives up after 4 minutes of silence.** Bytes and refusals count as life. The
device's own repeated ask does not, or it would never end. Four minutes is long enough
for a tile nobody has built: the first refusal queues the build on the server, and the
device asks again after 90 s and after another 180 s. It is short enough for the
battery, since a map with the radio up does not sleep. The points get 45 s of
silence, and the whole of it ends after 20 minutes whatever the phone does. **The
bounds stand still while a menu is open**, because the map's `loop()` does: a device
put down with a menu open after a jump stays awake, as it does in Follow.

**A tile already refused does not settle an ask.** The phone answers from every
missing tile on the screen, and the device counted only those it had not been refused.
So one old refusal closed the ask with a slow tile still on the wire, and a minute
later the next ask made the phone start that tile over, again and again. Seen in the
simulator with a stand-in phone, 2026-12-29: the tile never landed within the four
minutes of the run, and lands since. It was so in Follow too.

**Points are counted by what is on the card**, not by files that landed. The phone may
be sending tiles for the old screen at the same time.

**With `Auto sync` off nothing is fetched**, because that setting says whether this
screen may spend the phone's data. It is off by default.

The notice over an empty map no longer says `Connect the phone app` when the screen
itself keeps the radio down. It says `Get it from Home > Sync`, which works: the
missing tiles are on the list that screen reads.

Walked in the simulator 2026-12-29 with a stand-in phone and our CDN: Brno appeared
some seconds after the jump, a tile the server did not have was built and came with
the second ask, four point shards came, no phone ended it after 4 minutes, and
`Follow mode` brought the radio back.

**On an X3 with the app on an S10, 2026-12-29, before the overview** (`env:default` at `2852baab`, ELF
`475293d5`, app 0.3.15), one run each:

| jump to | rung | tiles | map on the panel after |
|---|---|---|---|
| Brno | 3 m/px, z13 | 4, together 2,068 kB | **4 min 48 s** |
| Znojmo | 12 m/px, z11 | 1 of 41 kB, a second one refused | **13 s**, radio start and reconnect included |

- **Nothing is drawn until the last tile is in.** The redraw waits while a transfer
  runs, and the next tile begins 60 ms after the last. Brno's first tile was on the
  card after 70 s, behind hatch.
- **Zooming at the place fetched nothing.** The fetch had ended with the first frame
  that has its tiles, the radio was down, and the next rung was hatch. Fixed since.
- The points came after the tiles: two shards in 17 s, two refused.
- A tile the server had to build was refused again after 90 s. Another one was ready
  some 2 minutes after it was asked for, so the third ask is the one that counts.
- Lowest free heap 11.0 kB, no reset. The header dropped its signal bars with the
  radio.

**Observe without any fix** became possible with this feature. `composeCurrent()`
draws it, the menu offers `Follow mode` as the way out, and Follow then shows
the waiting screen, because there is no rider to go back to.

**With the overview, the same board, phone and app, the same evening** (`a6c53678`,
ELF `911abe33`), one run each, from the press to the map on the panel:

| what | tiles | time |
|---|---|---|
| jump to Sopron, rider's rung 6 m/px, opened at 12 m/px | 2, 82 kB | **17 s** |
| zoom in there to 6 m/px, radio start included | 4, 179 kB | **33 s** |
| jump to Mikulov, first tile only, radio start included | 1 of 2, 33 kB | 12 s |
| zoom to 6, then 3 m/px while tiles were still coming | 2, 196 kB | 31 s from the last press |
| pan onto new ground, two times | 2 each | 21 and 25 s |

- The app dropped the tile on the wire at each zoom and sent the first new one 0.2 s
  after the ask.
- Six radio starts in eight minutes: 22.8 kB free after each, 75.9 kB after each stop,
  lowest 10.3 kB. No drift, no reset.
- `Follow mode` came back at the rider's own rung.
- Not tried: a place whose detail is half a megabyte a tile, which keeps its minutes.

## What it costs

`env:default` built twice on one machine, 2026-12-28: this branch at `eed668f3`
against its fork point `bd40ee97`. **+14,026 bytes of flash, 0 bytes of static
RAM.** That was before the name lists. The search holds one block on the heap while
its screen is up: 8.9 kB then, 11.6 kB with the lists, and about 7.5 kB since the
readers share one place, by the compiler's sizes.

**One reader at a time.** A tile, a shard and a list each have a reader with its own
buffer, 5.4, 1.1 and 1.3 kB, and only one file is ever open. So they sit in one
`std::variant`, and the copy of the hits that a list needs for its way back sits with
the list reader, under the tile reader's size. A `static_assert` says when that stops
being true.

## Try it without a board

```
cmake --build build/test --target place_search
build/test/map_place_search/place_search <mirror> pezin 48.6 17.3
```

It is the device's own search over a real tile tree. The two ranking faults
above were found this way, and the made-up fixtures had shown neither.

## How others do it

`[read]` Offline Map, the closest competitor, has place search in its packs
(parent repo, `docs/prior-art-touch-licorice-offlinemap.md`). Phone map apps ship
a prebuilt search index next to the map. We do not need one at this size: the
names of a region are tens to hundreds of kilobytes. An index would pay off only if the card walk turns
out slow on a board. It did, see the X3 below; the walk has cheaper fixes left first.

## On a board: X4 Classic, 2026-12-28

`env:x4c` at `eed668f3`, ELF `4fe834de`, ESP32-S3 with PSRAM. Driven over serial
with `CMD:BUTTON`, frames read with `CMD:SCREENSHOT`. One frame was judged on the glass, by the
maintainer: the result list, drawn with a fast refresh over the keyboard, shows no
ghost of it. The maintainer typed `mod` by hand and called it bearable.

| what | measured |
|---|---|
| search, 8 files, 28 names | 95 ms |
| search, 9 files, while a tile was arriving | 104 ms |
| search, 10 files, 35 names, 5 hits | 119 ms |
| free internal heap, map with a phone linked | 173.9 kB |
| free internal heap, result list up, phone linked | 173.3 kB |
| presses to type `mod` and press OK, from the opened keyboard | 27 |
| the same by hand, a person's first try | 34 presses, 42 s |

**The card was nearly empty, so the times say nothing about a full one.** About
12 ms a file here. The heap is not the C3's either: this board has PSRAM.

Passed:

- Map menu, keyboard, list, jump. The place is ringed. `Follow mode` goes back
  to the rider and the phone reconnects.
- A name that is not there shows `Not on this card`. One letter shows
  `Type at least two letters`.
- Back from the list keeps the typed text. Back from the keyboard goes to the map.
- 82 s on the keyboard with an Android phone linked: no disconnect.
- After a cancel the next fixes land. Tested with a laptop sending one every 3 s.
  A phone that does not move sends only one fix per connection, so it cannot
  show this.
- A 65 kB tile arrived whole, CRC good, with the keyboard up for most of it. A
  search during a second transfer worked, and it already read the first tile.

`advertising restart failed` in the log when a pick drops the link is not from
the search. A plain `Look around` prints the same line.

## On a board: X3 with a full card, 2026-12-29

`env:default` at `eed668f3`, ELF `f63bc8e7`, ESP32-C3, no PSRAM. The card is the
maintainer's own: 266 tiles that the walk reads, and 10 point shards.

| search | time | names | bytes read |
|---|---|---|---|
| `mod`, 16 hits and more | **11.7 s** (two runs, 11.72 and 11.74 s) | 9,560 | 2,036 kB |
| `mod`, while a file arrives over Bluetooth | 13.2 s | 9,560 | 2,036 kB |
| `qqq`, no hit | 8.2 s | 9,560 | 1,056 kB |
| `qqq`, `Useful places` off | 4.1 s | 1,884 | 79 kB |
| `mod`, `Useful places` off, 3 hits | 4.1 s | 1,884 | 80 kB |

| free heap | |
|---|---|
| map, no phone | 25.5 kB |
| keyboard | 22.7 kB |
| list up, no phone | 15.0 kB |
| list up, a client linked, a transfer running | 14.6 kB |
| lowest since boot | **9.8 kB** |

**The heap holds, the time does not.** The lowest mark fell between two returns
to the keyboard, and the keyboard opens while the search block of about 9 kB is
still held `[read]`. The two are not proven to be one thing.

Where the time goes:

- **Tiles: 15 ms a file, for 0.3 kB each.** So it is the walk and the
  opening, not the reading. The walk already has the file open from the directory, closes it, and
  opens it again by path.
- **Point shards: 4.1 s for ten files, 7.6 s when something matches.** A match
  pays for the checksum over the whole file and a second pass.
- **The name window does not work as its comment says.** A repeated name points
  back into the pool. On the local mirror (47 shards, 572 kB) a no-match search
  refills the window 1,565 times for 10,341 names and reads 1,170 kB. A bigger
  window is worse: at 4 kB it is 913 refills and 3,537 kB.

**One shard was one step, and that broke the 40 ms slice.** One `loop()` took
2.4 s. Meanwhile no key is read. A press of Back that starts and ends inside it is
lost `[read]`, because buttons are sampled from the loop. An injected
`CMD:BUTTON` waits in the serial buffer, so it cannot show this.

Passed: the right places on top, `Searching the card...` on the panel, Back during
the search, the jump and `Follow mode`, a 65 kB file received whole with the
search running, no reset.

## On a board: X3 with nine name lists, 2026-12-29

`env:default` at `3e6abea5`, ELF `c380f06d`, the same board and card as above, plus
nine `.tin` files (39,919 names, 811 kB) pushed over Bluetooth at 7.3 to 7.9 kB/s.
No phone linked. One run each.

| search | time | names | bytes read |
|---|---|---|---|
| `mod`, no lists on the card yet | **4.4 s** (was 11.7 s) | 1,915 | 732 kB |
| `mod`, nine lists | **6.6 s** | 40,825 | 1,513 kB |
| `qqq`, nine lists, no hit | 5.9 s (was 8.2 s without lists) | 40,794 | 1,268 kB |
| `brno`, nine lists, 7 hits | 5.8 s | 40,794 | 1,268 kB |
| `mod`, nine lists, while a file arrives over Bluetooth | 8.4 s (was 13.2 s) | 40,825 | 1,513 kB |

Finding the files takes 0.8 to 1.0 s of that.

- **Brno has no tile on that card and is the first row.** The jump shows the hatch
  and `No map data here yet`, and `Follow mode` brings back a map frame equal to
  the first one, pixel for pixel.
- **No loop over 568 ms.** That is the map opening itself, and the log prints only a
  new maximum. So the 2.4 s step is gone, and the longest step of a search is
  somewhere under 568 ms, not known closer.
- No reset, no failed file. The file sent during the search arrived whole.

| free heap | |
|---|---|
| map, no phone, after a boot | 25.5 kB |
| lowest, search with lists | 12.1 kB |
| lowest, search with lists and a transfer running | **6.3 kB** (was 9.8 kB) |

**The low mark was the weak point.** The search block had grown by 2.7 kB with the
lists. It is 4 kB smaller since the readers share one place ("What it costs"). The
same board, card and steps at `3b756bbd`, ELF `34452718`, the same day:

| lowest free heap | `3e6abea5` | `3b756bbd` |
|---|---|---|
| search with lists | 12.1 kB | **16.1 kB** |
| search with lists and a transfer running | 6.3 kB | **11.0 kB** |

The times did not move: `mod` 6.6 s, `qqq` and `brno` 5.9 s, `mod` with a transfer
8.9 s against 8.4 s, one run each.

A `3003 ms (activity: 1 ms)` loop in the log is the bench, not the search:
`CMD:SCREENSHOT` came up short and its write waited out its 3 s limit.

## On a board: X4 Classic and T5 S3 Pro, 2026-12-29

**X4 Classic with the app on an S10** (`env:x4c`, app 0.3.15, `Auto sync` switched on
for the test, no name lists on the card), one run each:

| build | what | result |
|---|---|---|
| `a6c53678` | search | 78 ms |
| `a6c53678` | jump with `Auto sync` off | hatch, and the notice names `Home > Sync` |
| `a6c53678` | jump, overview at z11 | 4 tiles, map after **20 s** |
| `a6c53678` | zoom in there | map after **18 s** |
| `6c43b0b3` | search | 96 ms, 16 files |
| `6c43b0b3` | jump to a place with two of its four z13 tiles on the card | those two drawn after 2 s, the other two after **23 s** |

**A zoom at the place moved the rider's own rung**, found on this board. It happened
only when the place opened at that very rung: no temporary one was set then, so the
zoom went into the ride's, was saved, and `Follow mode` came back at 12 m/px instead
of 3. Every walk before it had opened at another rung. Fixed in `df932600`.

**T5 S3 Pro at 540x960** (`env:t5s3pro` at `6c43b0b3`, ELF `ef874c75`, no name lists,
position from its own GNSS mode): 16 hits in 6.6 s over 181 files. A jump by keys and a
jump by a finger both landed. The finger went to the `Down` and `Select` boxes.

**A tap on a result row does nothing with Settings > `Controls` on buttons only**, which is what
that board had. That is the mode's rule, and every list but the wallet's keeps it
(`touch-modes.md`, `src/util/ContentTap.h`). With touch anywhere the rows go through
`handleListTouch()` like the other lists. **Not tried on a board.**

## What is still open

1. **Keys during a search on a C3, by thumb.** The long step is gone by the log; an
   injected `CMD:BUTTON` cannot show a lost press.
2. **`Searching the card...` on the glass.** Seen in a framebuffer read only.
