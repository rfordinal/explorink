# Webserver Endpoints

This document describes the HTTP, WebSocket, WebDAV, and discovery endpoints
available while ExplorInk is in File Transfer mode.

- HTTP server: port 80
- WebSocket upload server: port 81
- UDP discovery listener: port 8134
- WebDAV: port 80, handled by the same HTTP server

Examples use `explorink.local`. The real hostname is per-device --
`explorink-x4.local`, `explorink-x4pro.local`, `explorink-t5s3pro.local` --
built from `DeviceIdentity::activeBoardId()`
(`lib/DeviceIdentity/DeviceIdentity.cpp`) so several ExplorInk devices on one LAN stay
distinguishable; see `CrossPointWebServerActivity.cpp`'s `apHostname()`. If
mDNS does not resolve on your network, use the IP address shown on the device
screen.

**Verified 2026-09-15**: flashed to an X3 (`default` env, commit `bc1d07fd`)
and the maintainer confirmed it works. X4 Pro, T5 S3 Pro and the X4 side of the
shared `default` binary only got a clean compile (`pio run -e x4pro`, `-e
t5s3pro`, `-e simulator`) -- not yet flashed for this change.

## HTTP Pages

| Method | Path | Purpose |
|--------|------|---------|
| `GET` | `/` | Home/status page |
| `GET` | `/files` | File manager page |

## What this server is not

The HTTP server is a config and file-transfer surface, nothing more. It is not
a reader shell, and it is not where reader features get a second UI.

On `develop` it is still the only way to get files onto the SD card over the
air. A BLE map-tile push exists on the `ble-map-transfer` branch and is not
merged here yet; when it lands, HTTP stops being the tile path.

Routes are registered in one place, `src/network/CrossPointWebServer.cpp:134-154`.
Read that list before trusting this document.

Endpoints removed from the fork (2026-08-05), and why:

| Removed | Reason |
|---|---|
| `GET /fonts`, `GET/POST /api/fonts*` | SD-font manager is a reader feature. SD fonts still load at boot; only the web UI for installing them is gone. |
| `GET/POST /api/opds*` | OPDS is an ebook catalog. The device-side OPDS subsystem still exists (`src/OpdsServerStore.cpp` and 19 other files) and is a separate removal. |
| `GET /js/jszip.min.js` | Only fed the in-browser EPUB converter that lived in `FilesPage.html`. |
| `GET /settings`, `GET/POST /api/settings` | Device settings belong in the device menus. One settings surface, not two that can disagree. |
| `GET/POST /api/wifi*` | The Wi-Fi card lived on the settings page and had no other consumer. Wi-Fi is chosen on the device (`src/activities/network/WifiSelectionActivity.cpp`) -- you need Wi-Fi before the browser is reachable anyway. |

Removed 2026-09-14: the whole "Connect to Calibre" network mode
(`CalibreConnectActivity`, `NetworkMode::CONNECT_CALIBRE`) and its menu entry.
It ran the same web server in STA mode with Calibre-specific instructions on
screen; ExplorInk is not an ebook reader (`docs/thesis.md`), so a Calibre
wireless-transfer workflow was never in scope. `GET /api/status`, file
management and WebSocket upload are unaffected -- those serve the file manager,
not Calibre.

`FilesPage.html` was also rewritten as a plain file manager (list, upload,
download, mkdir, rename, move, delete). The EPUB-to-image conversion, cover
extraction and OPF parsing it used to do in the browser are gone. The file
JSON API it talks to is unchanged.

Flash cost before and after, measured from the `*CompressedSize` constants in
the generated headers:

| Blob | Before | After |
|---|---|---|
| `FilesPageHtml` | 48 985 B | 4 241 B |
| `jszip_minJs` | 28 379 B | removed |
| `SettingsPageHtml` | 5 647 B | removed |
| `FontsPageHtml` | 3 285 B | removed |
| `HomePageHtml` | 1 446 B | 1 419 B |
| **total** | **87 742 B** | **5 660 B** |

Whole image went 3 909 616 B to 3 797 821 B, about 109 KB. That figure is
approximate -- the baseline build predated one unrelated commit. The 82 082 B
blob figure is exact.

The image dropped ~13.6 KB when the settings and Wi-Fi handlers went, while
their HTML blob was only 5 157 B. The remaining ~8.4 KB is C++: five handler
bodies, each with its own ArduinoJson serialize/deserialize instantiation.
Likely but unverified -- a map-file diff would confirm it.

## The wallet is not written over Wi-Fi

**Every write verb refuses the wallet** (T-2103, 2026-12-02): `POST /upload`,
the WebSocket upload, `POST /mkdir`, `/rename`, `/move`, `/delete`, and WebDAV
`PUT`, `DELETE`, `MKCOL`, `MOVE` and `COPY`. The answer is
`403 wallet files are written over Bluetooth only` -- `400` with the same
text for `POST /upload`, whose errors all come back that way; `ERROR:` plus
the text on the WebSocket; and a per-item reason inside `/delete`'s failure
list. Every one of those answers was read off an X3 on 2026-12-02
(`docs/wallet-crypto.md`, "The card holds EWA2 or a refusal"). Reads are unchanged: the
files are sealed, and `GET /api/hash` still answers for them.

What counts as the wallet is `src/activities/wallet/WalletWebGate.h`,
`webPathReachesWallet()`, asked for every path a verb acts on -- both ends of
a rename or a move:

- `/explorink/wallet` and everything under it -- `index.enc`, `index.bak`,
  `l/*`, `m/*` and the assets;
- its parents, `/` and `/explorink`, because moving or deleting a parent acts on
  the wallet without naming it. **Creating** a missing `/explorink` with
  `/mkdir` or `MKCOL` is allowed: it harms nothing, and a fresh card otherwise
  had no way to grow the tree over Wi-Fi;
- the legacy root `/trailink` the same way, because `CardRootMigration` renames
  it to `/explorink` at boot when `/explorink` is absent -- and `/mkdir` or
  `MKCOL` anywhere under it is refused too, because both create missing
  parents: next to `/explorink` a second root makes the migration refuse, and
  on a card whose migration once failed it strands the wallet under it;
- every spelling FAT resolves to those: any case, leading spaces, trailing dots
  and spaces, `.` and `..` components anywhere, an embedded NUL, and every short
  alias `explorink` (nine characters) can carry: `EXPLOR~1`, `EXPLO~10`,
  SdFat's own collision form `EXP~1A2B` (hex, `FatFile::makeUniqueSfn()`),
  Windows' `EX1A2B~1`, and Linux `nonumtail`'s `EXPLORIN`.

The alias rule is narrow on purpose. The first version refused any `~` in the
first two components, which also refused `/Book~1.epub` at the root -- and a
card written on Windows is full of such names. The second accepted only decimal
digits after the `~`, which let SdFat's hex collision alias through. Both were
found in review on 2026-12-02. What stays refused beyond the wallet is a handful
of short root names such as `/EX~1`; `/explorink/tiles/...`,
`/explorink/routes/...` and the rest are written as before
(`WalletWebGate.EverythingElseStaysWritable`,
`WalletWebGate.OnlyTheAliasesOfTheCardRootCountAsIt`,
`WalletWebGate.SdFatsOwnCollisionAliasIsTheCardRootToo`).

**Why refuse rather than seal.** The phone's Wi-Fi sync wrote its own `EWA1`
assets through `/upload` past the device's sealer, and an X3 drew a whole wallet
of noise (`docs/wallet-crypto.md`, "The card holds EWA2 or a refusal"). Sealing
here would need the same `wallet::AssetIngest` and, first, a way to know who is
sending: the BLE path runs inside a Noise session with a paired phone, this
server answers anybody on the network. Until both exist, the wallet goes over
BLE only.

## Device Status

### `GET /api/status`

```bash
curl http://explorink.local/api/status
```

Response:

```json
{
  "version": "1.0.0",
  "ip": "192.168.1.100",
  "mode": "STA",
  "rssi": -45,
  "freeHeap": 123456,
  "uptime": 3600,
  "device": "X4"
}
```

| Field | Type | Description |
|-------|------|-------------|
| `version` | string | Firmware version |
| `ip` | string | Device IP address |
| `mode` | string | `"STA"` for joined Wi-Fi or `"AP"` for hotspot mode |
| `rssi` | number | Wi-Fi RSSI in dBm; `0` in AP mode |
| `freeHeap` | number | Free heap in bytes |
| `uptime` | number | Seconds since boot |
| `device` | string | `"X3"` or `"X4"` hardware detection |

## Every response is gzipped, so `curl` needs `--compressed`

Without the flag `curl` writes the raw deflate stream to the terminal, which
prints as binary noise and reads exactly like a broken server or a wrong port.
It is neither. **Every example on this page assumes the flag**, and it is left
off below only to keep the lines short:

```bash
curl -s --compressed "http://<device-ip>/api/files?path=/"
```

Cost one wasted call on 2026-09-04 pulling a power log off a T5 S3 Pro. A
browser sends `Accept-Encoding` on its own, so this only ever bites a script.

## File Management

### `GET /api/files`

Lists files and folders under a directory.

```bash
curl "http://explorink.local/api/files?path=/Books"
```

Query parameters:

| Parameter | Required | Default | Description |
|-----------|----------|---------|-------------|
| `path` | No | `/` | Directory to list |

Response:

```json
[
  {"name":"MyBook.epub","size":1234567,"isDirectory":false,"isEpub":true},
  {"name":"Notes","size":0,"isDirectory":true,"isEpub":false}
]
```

Hidden dotfiles are omitted unless the device setting `showHiddenFiles` is
enabled. `System Volume Information` and `XTCache` are always hidden/protected.

### `GET /download`

Downloads a file from the SD card.

```bash
curl -OJ "http://explorink.local/download?path=/Books/MyBook.epub"
```

Query parameters:

| Parameter | Required | Description |
|-----------|----------|-------------|
| `path` | Yes | File path to download |

Protected dotfiles, `System Volume Information`, and `XTCache` cannot be
downloaded. EPUB files are served as `application/epub+zip`; other files use
`application/octet-stream`.

### `POST /upload`

Uploads a file with HTTP multipart form data.

```bash
curl -X POST -F "file=@mybook.epub" "http://explorink.local/upload?path=/Books"
```

Query parameters:

| Parameter | Required | Default | Description |
|-----------|----------|---------|-------------|
| `path` | No | `/` | Destination directory |

Successful response:

```text
File uploaded successfully: mybook.epub
```

Notes:

- **An existing file is refused, not overwritten.** The reply is
  `File already exists: <name>` and nothing is written -- measured 2026-09-17,
  four uploads out of four onto occupied paths. To replace a file, `POST
  /rename` it aside or `POST /delete` it first.
- EPUB cache data for the uploaded path is cleared after a successful upload.
- HTTP upload uses a 4 KB write buffer before flushing to the SD card.

### `POST /mkdir`

Creates a folder.

```bash
curl -X POST -d "name=NewFolder&path=/" http://explorink.local/mkdir
```

Form parameters:

| Parameter | Required | Default | Description |
|-----------|----------|---------|-------------|
| `name` | Yes | - | New folder name |
| `path` | No | `/` | Parent folder |

### `POST /rename`

Renames a file.

```bash
curl -X POST -d "path=/Books/old.epub&name=new.epub" http://explorink.local/rename
```

Form parameters:

| Parameter | Required | Description |
|-----------|----------|-------------|
| `path` | Yes | Existing file path |
| `name` | Yes | New file name, not a path |

Only files can be renamed through this endpoint. The old EPUB cache path is
cleared before the rename.

### `POST /move`

Moves a file into an existing folder.

```bash
curl -X POST -d "path=/Books/mybook.epub&dest=/Read" http://explorink.local/move
```

Form parameters:

| Parameter | Required | Description |
|-----------|----------|-------------|
| `path` | Yes | Existing file path |
| `dest` | Yes | Existing destination folder |

Only files can be moved through this endpoint. The old EPUB cache path is
cleared before the move.

### `POST /delete`

Deletes one or more files or empty folders.

```bash
curl -X POST -d "path=/Books/mybook.epub" http://explorink.local/delete
curl -X POST -d 'paths=["/Books/old.epub","/OldFolder"]' http://explorink.local/delete
```

Form parameters:

| Parameter | Required | Description |
|-----------|----------|-------------|
| `path` | Yes, unless `paths` is provided | Single path to delete |
| `paths` | Yes, unless `path` is provided | JSON array of paths to delete |

Protected items cannot be deleted. Non-empty folders are rejected. EPUB cache
data for deleted files is cleared.

## WebSocket Upload

### Port 81

The WebSocket path is used for fast binary uploads from the file manager.

Connection:

```text
ws://explorink.local:81/
```

Protocol:

1. Client sends text: `START:<filename>:<size>:<path>`
2. Server replies `READY`
3. Client sends binary chunks
4. Server sends `PROGRESS:<received>:<total>` every 64 KB or at completion
5. Server sends `DONE` when complete or `ERROR:<message>` on failure

Example session:

```text
Client -> START:mybook.epub:1234567:/Books
Server -> READY
Client -> [binary chunk]
Server -> PROGRESS:65536:1234567
...
Server -> DONE
```

Error messages include:

| Message | Cause |
|---------|-------|
| `ERROR:Upload already in progress` | A second upload was started before the first completed |
| `ERROR:Invalid START format` | Malformed START message or invalid size token |
| `ERROR:Failed to create file` | Destination file could not be opened |
| `ERROR:No upload in progress` | Binary data arrived without a matching START |
| `ERROR:Upload overflow` | Client sent more bytes than declared |
| `ERROR:Write failed - disk full?` | SD write failed |

Incomplete WebSocket uploads are deleted on disconnect or error.

## WebDAV

The same HTTP server registers a WebDAV-compatible handler for file manager clients.

Supported methods:

```text
OPTIONS, GET, HEAD, PUT, DELETE, PROPFIND, MKCOL, MOVE, COPY, LOCK, UNLOCK
```

Notes:

- `PUT` writes to a temporary `.davtmp` file first, then renames it into place.
- Protected paths are rejected.
- `LOCK` and `UNLOCK` are accepted for client compatibility only. The server
  does not implement full WebDAV Class 2 locking semantics such as persistent
  locks or lock discovery.

### `GET` sent one byte per file, and then reset the board

Two separate defects, found 2026-09-05 and 2026-09-06 pulling logs off a
LilyGo T5 S3 Pro. Both are fixed. Both were upstream's.

**One byte per file.** `handleGet()` ended in `client.write(file)`. That worked
while `Storage.open()` returned an SdFat `FsFile`, which derives from `Stream`:
the call matched `NetworkClient::write(Stream&)` and streamed the file.
Upstream's `6ff5fcd9` (2026-02-28, thread-safe `HalFile`) wrapped it, and
`HalFile` derives from `Print`, not `Stream` (`lib/hal/HalStorage.h`). The
overload stopped matching, the compiler took `HalFile::operator bool()`,
promoted the `true` to `uint8_t` and wrote a single `0x01`. The call site never
changed; its meaning did, and nothing warned, because every step is a legal
conversion.

The reply still carried the real `Content-Length`, so clients waited for a body
that never came and reported a truncated transfer rather than an error. That is
why it read as a flaky network for six months. `WebDAVHandler.cpp` now calls
`Storage.readFileToStream(path, client)`. Verified on hardware 2026-09-06: a
7401-byte `power.csv` returns exactly 7401 bytes.

**Then a big file reset the board.** With bytes actually flowing, a 732 765-byte
tile reset the device 16 s in, 545 kB delivered:

```text
[179485] [DBG] [DAV] GET /trailink/base/13/4485/2842.tib
E (195459) task_wdt: Task watchdog got triggered ... - loopTask (CPU 1)
E (195459) task_wdt: Aborting.
```

`SDCardManager::readFileToStream()` streamed in a loop that never blocked, so
`loopTask` could not feed the watchdog. Fixed in the SDK fork, which now yields
every 100 ms (`freeink-sdk` `55a4958`, upstream PR Free-Ink/freeink-sdk#83).
The same file now completes in 6.7 s, and two downloads of it are byte-for-byte
identical.

**Yielding tripled throughput** rather than costing any: ~34 kB/s before the
reset, ~109 kB/s after. Holding the core starved the networking stack.

**Still open: a large `GET` blocks `loopTask` for about 7 s.** Measured
2026-09-06, `New max loop duration: 7197 ms` for that tile. Under the watchdog
now, but it is one reason `loop_max_ms` reads in seconds and why the task
watchdog cannot be tightened. Moving the transfer off `loopTask` would settle
it; nothing has measured what that would cost.

The one-byte bug is still live in CrossPoint `develop`
(`src/network/WebDAVHandler.cpp`, `client.write(file)`) and is reported there.

## UDP Discovery

The server listens on UDP port `8134`. When it receives the text payload
`hello`, it replies to the sender with:

```text
explorink (on <hostname>);81
```

The final field is the WebSocket upload port.

## Network Modes

### Station Mode (STA)

- Device joins an existing 2.4 GHz Wi-Fi network.
- The per-device hostname (`explorink-x4pro.local`, ...) is advertised with
  mDNS when available.
- `/api/status` returns `"mode": "STA"` and RSSI in dBm.

### Access Point Mode (AP)

- Device creates an open hotspot named after itself, e.g. `ExplorInk-X4Pro`.
- The device shows a Wi-Fi QR code and URL QR code.
- The fallback IP is typically `192.168.4.1`.
- `/api/status` returns `"mode": "AP"` and `"rssi": 0`.
