# Find a place: jump the map to a name

Map menu, `Find a place`: type a name, pick a row, the map goes there. Works on
a board with keys only, with no phone and with no fix (T-2160).

**It is not routing.** It moves the viewport and nothing else. No path is
computed, nothing is followed, and the device still never says whether you are
going the right way.

**Status 2026-12-28: host tests and the desktop simulator. Never run on a
board.** What a hardware pass has to check is at the bottom.

## Decided: the search runs on the device, over the tiles already on the card

Two choices were open: search on the device, or on the phone, which has a real
keyboard and would only send a coordinate.

**Device.** A search that needs a phone is one more dependency to remove later,
and the riders who asked for this hold a reader with keys.

**No index and no new file.** Every tile already carries its place names in a
layer of its own (layer 4). A reader reaches it through the tile's directory and
never touches the roads. So the feature works on a card that was filled before
it existed, and nothing has to be published, synced or kept fresh.

Measured on the local tile mirror, 2026-12-28, with the tile generator's reader:

| level | tiles | place names, bytes | what it adds |
|---|---|---|---|
| z11 | 110 | 14.6 kB | city, town, village |
| z12 | 355 | 31.3 kB | hamlets, city districts |
| z13 | 1,167 | 23.4 kB | 0 names that z12 does not have |

So z13 is read only where the card has no z12 tile over it. That is what a card
looks like when the map was only ever used at the closest zoom.

## What is searched

1. **Settlements**, from the tiles.
2. **Landmarks and useful places**, from the point shards. Skipped when the
   point layer is switched off in Settings.

**Transport is left out.** A stop is named after its town: the first version
answered "pezin" with Pezinok and fifteen bus stops. `Useful places` is where a
rider looks for a stop.

**Streets are not searched.** Their names are in z13 only (layer 8), so finding
one means opening every z13 tile on the card.

**A place outside the downloaded area is not found**, because its name is
nowhere on the card. The screen says `Not on this card`, never that the place
does not exist. T-2161 in the parent repo is the list of names that would close
this.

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

The search runs in 40 ms slices from `loop()`, so Back works while it reads. The
loop task outranks the render task, so the pause after each slice is the only
time the `Searching` frame gets.
Back from the list goes to the keyboard with the name still in it. Back from the
keyboard goes to the map.

A pick enters Observe, the same as `View on map`, and rings the place. The
existing Observe rule comes with it: **the phone link goes down until `Follow
mode`** (`map-observation-mode.md`). Tiles missing at the new place are written
on the missing list and come with the next Sync, not at once.

**Observe without any fix** became possible with this feature. `composeCurrent()`
draws it, the menu offers `Follow mode` as the way out, and Follow then shows
the waiting screen, because there is no rider to go back to.

## What it costs

`env:default` built twice on one machine, 2026-12-28: this branch at `eed668f3`
against its fork point `bd40ee97`. **+14,026 bytes of flash, 0 bytes of static
RAM.** The search holds one block of about 9 kB on the heap while its screen is
up; the heap on a board is not measured yet.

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
names are tens of kilobytes. An index would pay off only if the card walk turns
out slow on a board, and that is the first thing to measure.

## What a hardware pass has to check

1. **How long a search takes.** The device logs it: `[FIND] N hits in M ms`. On
   an X3 or X4 (slowest chip) and with a full card. Nothing predicts it: the
   walk is hundreds of file opens, and the laptop does them from cache.
2. **Heap on the C3.** The search holds about 9 kB while the map is still in
   memory. Read `CMD` heap output with the list up.
3. **Typing three letters with four keys** on an X4 Classic. Is it bearable.
4. **The ghost** after the map, the keyboard and the list, and back.
5. **Back from the keyboard** returns to the map and does not leave it.
6. **Search with a phone connected**, for a minute, then cancel: the link is
   still up and the next fix lands. Once more with a tile transfer running.
7. **`Searching the card...` appears promptly** after OK, and the keyboard does
   not stay on the glass.
