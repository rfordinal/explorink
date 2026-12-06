# Wallet test scenarios

**Run every scenario here after any change that touches the wallet.** Not the
ones that look related -- all of them. The wallet is one chain (enroll, unlock,
ingest, read) and the defects found so far were all in the seam between two
rungs, where a change to one end looked harmless from the other.

**A rung that lands adds its scenarios here, in the same pass.** The list is the
regression suite; a scenario that exists only in a session's head is gone when
the session ends. `../../../docs/TODO.md`, section "Wallet: the key is born on
the device", is the ladder this follows.

Scenario ids are stable (`W1`, `W2`, ...). **Never renumber** -- a session
report says "W7 failed" and that has to mean the same thing next month.

## Before you start

- **Two chip families, not one board.** `ENABLE_WALLET` is set in `default`,
  `x4pro` and `t5s3pro` and in no release env (since 2026-12-06; before that it
  was in `base`). One C3 (`env:default`, X3) and one S3 (`env:t5s3pro` or
  `env:x4pro`). A change outside `#if ENABLE_WALLET` -- the Bluetooth receiver,
  the pattern gate -- also needs a flag-off build on a board, because that is
  the code a release runs.
- **Only the C3 can be unlocked by a wallet command. An S3 is unlocked by
  walking its pattern.** `ENABLE_WALLET_TEST_CMDS` is set in `env:default` and
  in **no** other environment, and the whole block goes with it --
  `WALLETPROVISION`, `WALLETUNLOCK`, `WALLETLOCK`, `WALLETSTATUS`,
  `WALLETBENCH` and `GOTO_WALLET` (`src/main.cpp`, the `#if` above
  `WALLETBENCH`). Measured 2026-11-28 on an X4 Pro: `CMD:WALLETSTATUS` and
  `CMD:GOTO_WALLET` both silent.
  **That does not mean a thumb is required.** `ENABLE_BUTTON_CMD` is set in
  `env:x4pro` and `env:t5s3pro`, so `tools/press.py` walks the gate from the
  host exactly as a thumb does -- which is how T-2094's enrollment ran on an
  X4 Pro (`wallet-crypto.md`). What a host needs on an S3 is the **board's
  pattern**, not a finger.
  **So pick the board by what its wallet is.** A board whose wallet predates
  the pattern gate cannot be opened by anything, and a board nobody recorded a
  pattern for is the same problem. **Do not guess one** -- ten wrong walks
  refuse the wrap and the board then needs a re-provision (W12).
  **A bench board's pattern is recorded in the parent repo's
  `tools/devices.json`** (field `wallet`), which is private; never in this repo,
  which is public. A board missing from it has an unknown pattern.
- **A provisioned board shows the gate whatever its card holds** (T-2109,
  `walletEntryDecide()` in `src/activities/wallet/WalletEntryDecide.h`). Before
  that fix the card decided: a provisioned board with an empty card drew "No
  wallet on the card" and no gate -- measured on `t5s3pro-b`, 2026-11-28 -- and
  the first unlock there was `CMD:WALLETUNLOCK` or nothing. A board on firmware
  older than that fix still behaves the old way; ask the board which build it
  runs before reading a missing gate as a regression.
- **Traps the S3 run of 2026-11-28 paid for**, in the order they bite:
  1. **A T5 S3 Pro with `mapGnssPosition=1` never starts BLE on the map**, so
     every push finds no board (`ble-advertising.md`, "When it advertises").
     `CMD:SETTING mapGnssPosition 0` for the run, back to `1` after.
  2. **On the map, a `CMD:` line can be eaten by the map console.**
     `CMD:SETTING` and `CMD:GOTO_WEBSERVER` both vanished there, with
     `[MAPCON] rx:` logging a line of log text glued to the command.
     `CMD:GOTO_WALLET` first, then the command, then `CMD:GOTO_MAP` again.
  3. **Wallet pushes happen on the wallet screen now (T-2098)**, so the idle
     clock is checked while they run. A transfer in flight holds it off
     (`WalletSyncLink::service()`); the gap before the first push does not, so
     push within 120 s of the last button press.
  4. **Name the board: `blepush.py --address`.** Several boards advertise the
     same service. Read the address off a scan (`--address 00:00:00:00:00:00`
     prints who is advertising); `t5s3pro-b` is `30:ED:A0:A8:37:75`.
     `--chunk 180` is no longer needed: `blepush.py` caps a write at the 512
     bytes NimBLE takes (`BLE_ATT_ATTR_MAX_LEN`) since T-2098; an MTU-sized 514
     was what drew `Invalid Attribute Value Length`.
  5. **`walletgen.py --panel t5s3` exists only on the parent's
     `wallet-cardroot` branch** (2026-11-28). An `x4` asset on a T5 S3 Pro is
     refused `ERR wrong panel`, correctly; a manifest is not, because it names
     a panel and is sealed without being drawn.
- **Take the device lock for the whole block of device work**, not per command
  (`../../../docs/synchro.md`). **Ask before every flash.** Archive the build
  after the upload.
- **Some scenarios need a dev build** (`-DENABLE_WALLET_TEST_CMDS=1`, set only in
  `[env:default]`). They are marked *devel*. A release build must never carry
  them, so the product-path scenarios below are the ones that matter most: they
  use buttons and nothing else.
- **A board that has a wallet cannot run the setup scenarios again** until
  something clears the wrap. Until T-2099 lands that is
  `esptool erase-region` over NVS. Plan which board takes which group.

## Host tests: run these first, they cost seconds

```
cd firmware/explorink/test
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target WalletTest PatternLockTest MapTransferTest SyncChannelTest -j8
./build/wallet/WalletTest && ./build/pattern_lock/PatternLockTest && ./build/map_transfer/MapTransferTest && ./build/sync_channel/SyncChannelTest
```

All four must be green before a board is touched. For a change to the IV or
the header, also run `python3 scripts/mutation_check.py test/mutation/t2114.json
--cpus 0,2` -- 7 mutants, all must die. They cover the arithmetic,
the ingest state machine, the pattern rules and -- since T-2106 -- the transfer
receiver's own decisions; they cover **no** panel, no card and no radio.

### What `MapTransferTest` now reaches, and what it does not

T-2106 lifted the receiver's frame parse, its begin ladder and its chunk state
machine into `../src/activities/map/MapTransferDecide.h`, so the **refusal
decisions** behind these scenarios are now driven by 45 host cases instead of
only by a board:

| Scenario | What the host now decides | What still needs a board |
|---|---|---|
| W20 | `wallet locked` is the answer for an asset with no key, and it is the *first* answer -- before the no-panel gate | That nothing reached the card |
| W22 | A plain tile push passes every wallet gate untouched | The read-back CRC, the rename, the `OK` |
| W30 | `manifest too big` fires one byte over the cap and not at the cap | That no bytes were sent, and the `ERR` reaching the phone |
| W34 | `wallet locked` for the manifest, ahead of the cap check | Same |
| W37, W40, W41, W42 | `not a wallet file` is answered **after** `busy` and before anything builds a path | That no directory was created |
| W39 | `bad path` is the first refusal of all, ahead of the subscription and busy gates | That the sealed file of that name is untouched |
| W43 | Nothing: the parse-and-rebuild is `WalletTest`'s | The card holding exactly one lower-case entry |

**A decision test retires no scenario.** It answers "did the gate fire, in the
right order, with the right words" and says nothing about the card, the panel,
the sealing bytes or the radio -- which is the whole of what these scenarios are
for. Run them all, as before.

Two more things the host now covers that no scenario here ever did: the chunk
state machine (a repeat, a gap, a reorder, an overrun, a whole file walked
chunk by chunk) and the stale-transfer reclaim at its exact 30 s boundary.

## A. Setup, on the device (T-2094)

| # | Scenario | Expected | Why it is here |
|---|---|---|---|
| W1 | Cold board, no wrap in NVS: Home > Wallet | Offers setup. Reached with buttons only | The product path. A board that needs a laptop is the thing this rung removed |
| W2 | Pick a start cell, walk 8-12 points, walk the same again, save | Wallet exists. *devel:* `CMD:WALLETSTATUS` reports the wrap and that start cell | The whole rung |
| W3 | Second walk differs from the first | Nothing stored, back to the first walk, retry works | A mismatch that stored anything would lock a rider out of their own documents |
| W4 | Cancel mid-enrollment (BACK), then reopen Home > Wallet | Still offers setup. Nothing in NVS | Both walks must be wiped on every exit path, cancelled included |
| W5 | Reboot, open the wallet, walk the saved pattern | Unlocks | The wrap survives a power cycle |
| W6 | Reboot, walk a different legal pattern | Refused, failure counted | A wrong walk must not open the wrap |
| W7 | Walk shorter than 8 points | Refused before any PBKDF2 runs | The wallet's floor is 8, not the gate's default of 4 |
| W8 | Board with a wrap made before the pattern gate (no start cell) | Says "This wallet predates the pattern lock / Set it up again" -- **not** "no wallet key" | Two different states; the panel said the wrong one once already (2026-11-26) |
| W9 | Board with no wallet key, card holds an encrypted wallet | Says "No wallet key on this device / This card was set up somewhere else" | The safety branch: never offer to mint a new key over documents it cannot see |
| W9a | Provisioned board, **empty** wallet directory, reboot, Home > Wallet | The gate, reached with buttons only. After the unlock: "No wallet on the card", and a push is then accepted | T-2109. The card used to decide, and a rider who rebooted between setup and the first sync could never unlock -- a locked board refuses every push. Run on both chip families |
| W9b | Provisioned board, **cleartext** tree on the card, key not in the session | The gate, then the cleartext list | The wrap decides, not the card. A locked board would refuse a sync onto this card too |

## B. The session key (T-2094)

| # | Scenario | Expected | Why it is here |
|---|---|---|---|
| W10 | Unlock, then leave the wallet screen open and untouched for 120 s | Key gone, gate again on the next action | `kIdleTimeoutMs`. A device left on a table must lock itself |
| W11 | Unlock, sleep the device, wake it | Key gone | Sleep wipes the key first thing |
| W12 | Ten consecutive wrong walks | Delays grow (1, 2, 4, 8, 16, 30 s), then the wrap is refused | Rate limiting. **Destructive:** the board then needs a re-provision |
| W13 | Wrong walks, then power cycle before the delay expires | The delay is still owed | The counter is in NVS and is written before the next attempt |
| W71 | Unlock, open the list, BACK to Home, open the map. Touch nothing for 120 s | Log `wallet locked (idle, off the wallet screens)` about 120 s after the last wallet-screen press; Home > Wallet then asks for the pattern. *devel:* `CMD:WALLETSTATUS` reads `unlocked=0` | T-2113 item 1. Before it the idle lock ran only on the wallet screens, the map holds auto-sleep off, and the key stayed in RAM for hours. W10 and W54 are its other half: a wallet screen still owns the clock, and a sealed transfer longer than 120 s still holds it off |

## C. Ingest: the device seals what arrives (T-2095)

Build a cleartext tree with `tools/walletgen.py` (no `--key`) and push it with
`tools/blepush.py --sealed` (or `--wallet-tree`) from a paired laptop; the board
must be unlocked and **on the wallet screen**. Since T-2098 a wallet file
anywhere else, or unsealed, is refused (section S).

| # | Scenario | Expected | Why it is here |
|---|---|---|---|
| W14 | Push a plaintext asset to an unlocked board | `OK <bytes> <crc32>` carrying the CRC of the **plaintext sent**; the file on the card is ciphertext | The rung. The reply means "arrived whole and was written", not "the card holds these bytes" |
| W15 | Pull that file off the card and decrypt it with K and the content IV | Byte-identical to the plaintext that was sent | The only proof the IV was right. A wrong IV is noise, not an error |
| W16 | Open the document on the panel after a reboot and an unlock | Draws | Same proof, through the product path |
| W17 | Flip one payload byte, keep the CRC honest | `ERR`, hash mismatch, nothing renamed | The device must check the prefix it derived the IV from |
| W18 | Push to `wallet/ab/<id>.DAT` (uppercase) | Recognised as a wallet asset and sealed | **Regression, 2026-11-27.** FAT folds case, so the lowercase gate let an attacker's bitmap replace a sealed document |
| W19 | Push a path with a `.` component, or a trailing dot or space | Refused | Same FAT equivalence, different spelling |
| W20 | Push a wallet asset while the wallet is locked | Refused at `begin`, nothing on the card. Since T-2098 the wallet screen exists only unlocked, so a locked board is reached on the map, where the answer is `ERR not paired` | Storing the plaintext "for now" is what this rung exists to prevent |
| W21 | Push an asset that already carries the encrypted flag | Refused | It was sealed under a key this board does not have |
| W22 | Push a map tile | Unchanged behaviour, read-back CRC included | **Regression.** The tile path must not notice the wallet exists |
| W44 | Push a large wallet asset to an unlocked board and lock the wallet with `CMD:WALLETLOCK` while bytes are still arriving | `ERR encrypt failed`, the `.part` file gone, the previous good asset still on the card and still opening | T-2104, item 1. Before it, a lock mid-copy could seal the rest under a half-zeroed key, pass both plaintext checks and rename over the good file. **A regression check of a lock between chunks, not a proof of item 1.** A `CMD:WALLETLOCK` lands between chunks, milliseconds apart; the race item 1 closes is microseconds inside one AES call, and the build before T-2104 already re-read the key per chunk, so it passes this row too. Item 1 is host-only (`WalletKeySlot.*`, `WalletIngest.AWalletLockedMidTransferEndsWithCipherFailed`). Locking needs the console while the push runs. Whether opening the port resets the board depends on the tool (`debugging_monitor.py` resets on open, `mapcmd.py` does not, parent repo notes); a port held open for the whole run is the untried way in (T-2104 plan, step 3). **Runs on a C3 only** (`env:default`): `CMD:WALLETLOCK` is behind `ENABLE_WALLET_TEST_CMDS`, which no S3 environment sets. **Not the power button**: sleep clears the key and then resets the chip, and whether the `ERR` and the `.part` removal finish before that is not established -- either way the good file is never renamed over by one sealed under a wrong or missing key (a last chunk borrowed just before the clear completes correctly sealed under K, and that replace is legitimate), and a `.part` left behind is truncated only when the same asset is pushed again (`O_TRUNC`, `MapTransferReceiver.cpp`, "A leftover .part") |
| W72 | Push the same wallet asset twice to an unlocked board, then a map tile twice | Each push `OK`; the card holds the one file under its own name and **no `<name>.old`**; the document still opens | T-2113 item 2. The second push of a path goes through the aside swap (`MapTransferReplace.h`): old aside, new into place, aside deleted. A failed rename -- the case the swap exists for -- cannot be made on a board; it is host-only (`MapTransferReplace.*`, including a re-push after a power cut whose rename then fails) |
| W73 | Unlocked, receive row on, `blepush.py --sealed --wallet-tree <tree> --address <board>`; then `CMD:BLEMTU 256`, BACK, re-enter the wallet (BLE restarts and logs `bench: preferred ATT MTU 256 set`), push again. Both chip families | Every `done` line reads `host task stack free` **at least 650 B** at both MTUs; the `host stack min ... after <step>` lines say which step set the low (`frame in`, `channel`, `reply sent`, `receiver`) and a `host stack low trace` follows each | T-2116. At 4,096 an S3 kept 60-68 B, an interrupt frame from the canary; 5,120 keeps 1,084-1,088 B, an X3 660-676 B, its low at a later BEGIN or the handshake reply (`map-memory.md`, "Measured: the S3 NimBLE host task stack in a sealed sync"). The probe lines exist only at `LOG_LEVEL` 2; `CMD:BLEMTU` needs `ENABLE_SETTING_CMD` and is not persisted. A USB hub drop silences the capture until the host writes to the port -- send any `CMD:` to bring it back; lines in between are lost, the board is fine |

### C2. The device picks the nonce (T-2114)

The device stores what it sealed as `EWA2`: 48-byte header, a 12-byte nonce
from its own RNG, IV = that nonce (`wallet-crypto.md`, "The sealer picks the
nonce"). Decrypt on the laptop with `tools/walletgen.py`'s `read_asset_file()`,
which reads all three IV forms. W15 above now reads "decrypt with K and the
**nonce**", and on a card written by this build its header is `EWA2`, not
`flags=03`.

| # | Scenario | Expected | Why it is here |
|---|---|---|---|
| W62 | Push one plaintext asset, pull the card's copy | Header `EWA2`, `flags=05`, bytes 4..31 except byte 20 identical to what was sent, 16 bytes longer than sent; decrypts byte-identical with K and the header's nonce | The rung, on a card. W15's shape for the new form |
| W63 | Push the **same** file twice, pull both copies | Two different nonces, two different ciphertexts, both decrypt to the same plaintext | The nonce is fresh per seal. Under the content IV the two were byte-identical, which is what the attack rode |
| W64 | **Negative.** Take a sealed asset's prefix and version off the card, push a known plaintext under them | `ERR hash mismatch` as before -- and the victim still opens. The proof that no keystream was replayed is host-only: `WalletIngest.AForgedPrefixDoesNotReplayTheVictimsKeystream`, because the `.part` is removed and carving the card's free space is not a bench tool | The attack itself. Run on the board only to see the refusal and that nothing good was harmed |
| W65 | Push an `EWA2` file (a sealed asset pulled off the card) back | `ERR bad asset`, nothing on the card | A sender must not supply the nonce |
| W66 | Open a document sealed **before** this build (`EWA1`, `flags=03`), on this build | Draws | Old cards keep their rule |
| W67 | Open an `EWA2` document after a reboot and an unlock | Draws | The product path through the new offset and IV. On an S3 whose K was born on the device this is the proof, because the laptop cannot decrypt without K |

## CM. The manifest: the device seals the list (T-2096)

The list is pushed as **plaintext** `wallet/manifest.json`; the device seals it
and installs it as `manifest.enc`. Nothing is ever written at the name it
arrived under.

| # | Scenario | Expected | Why it is here |
|---|---|---|---|
| W27 | Push a plaintext manifest to an unlocked board | `OK`, and the card holds `manifest.enc` and no `manifest.json` | The rung. An encrypted tree carries no cleartext list |
| W28 | Pull `manifest.enc` off the card and decrypt it with K | Byte-identical to the JSON that was sent; container v2, `walletVersion` in the clear matching the JSON | The only proof the envelope is the format's and not this device's own idea of it |
| W29 | Push the same manifest twice, compare the two files | Different bytes | A fresh nonce per write. One key and one nonce over two plaintexts breaks GCM outright |
| W30 | Push a manifest of 32,727 bytes | `ERR manifest too big`, refused at `begin`, no bytes sent | One byte over the cap the read path enforces. A sealer that accepted it would write a list this same board can never open |
| W31 | Push a manifest of exactly 32,726 bytes **on an S3** | Installs, and the file is exactly 32,768 bytes | The other end of the same cap. **C3 cannot reach it** -- an X3 with BLE up installs 20,480 and answers `ERR oom` at 22,528, which is a refusal and not a loss |
| W32 | Delete `manifest.enc` over the web server, leaving only `manifest.bak`, then browse | The documents are listed, and the panel says "Previous list, last sync unfinished" | The half-swap survivor. A FAT rename is not atomic, so this is the state a power cut between the two renames leaves |
| W33 | Sync once more after W32 | The line goes away, `manifest.enc` is back | The card repairs itself on the next completed install |
| W34 | Lock the wallet, push a manifest | `ERR wallet locked`, nothing on the card | Same rule as an asset: sealed, or not stored |
| W35 | Push a body that is not JSON | `ERR not a manifest` on the **first chunk** | The cheapest refusal there is, and it must not wait for the whole body |
| W36 | Push a manifest whose `formatVersion` this firmware does not know | `ERR not a manifest`, previous list still live | The inspection uses the read path's own parser, so a body that seals is a body that opens |
| W37 | Push `wallet/manifest.enc` or `wallet/manifest.bak` directly | `ERR not a wallet file` | **Regression, 2026-11-27.** The device's own outputs are not writable from the wire; the backup is the only list a half-installed card has |
| W38 | Push `wallet/MANIFE~1.JSO` | `ERR not a wallet file` | **Regression.** FAT's 8.3 alias is the same directory entry as `manifest.json` and a different string to a name gate |
| W39 | Push ` wallet/<shard>/<id>.dat` (leading space) | `ERR bad path`, and the sealed asset of that name is untouched | **Regression.** SdFat strips leading spaces, so this is one more spelling of one file. It replaced a sealed document with plaintext on a build without the check |
| W40 | Push `wallet/manifest.bak/<id>.dat`, then list the wallet directory | `ERR not a wallet file` and **no new directory** | **Regression.** The gate must run before the directory creation, and must check the whole path shape -- a directory named `manifest.bak` can never be deleted by this firmware |
| W41 | Push the bare path `wallet` | `ERR not a wallet file` | **Regression.** A regular file there and the wallet can never exist on that card |
| W42 | Push `wallet/<shard>/x.dat` (not 16 hex), or a shard that disagrees with the id | `ERR not a wallet file` | The accepted shape is the only one the read path can open |
| W43 | Push `wallet/<SHARD>/<ID>.DAT` in upper case, then list the shard directory | Exactly one file, named in lower case, sealed | **The request is parsed and the path is rebuilt.** The sender's spelling is a lookup key; the card path comes from sixteen validated hex characters and firmware constants, so no spelling can produce a second entry or a different file |

## S. The sync channel (T-2098)

Pairing and sealed transfer. The decision and the wire format are
`sync-channel.md`. Host first: `SyncChannelTest` (vectors, every refusal) and
`scripts/sync_channel_phone.py` (an independent Noise implementation). On a
board the laptop is the phone: `tools/blepush.py --pair-image` / `--pair`,
then `--sealed` or `--wallet-tree`, from the parent repo.
**Every push needs the accept open first** (T-2097): back on the list, select
**Receive documents**. It closes when the sync ends -- `blepush.py` sends DONE
at the end of a sealed push -- so a second push is a second Select. The row sits between the last document and Pair a phone.
`WalletAcceptTest` covers the rules on the host.

| # | Scenario | Expected | Why it is here |
|---|---|---|---|
| W45 | `CMD:SYNCSELFTEST` (*devel*, C3 only) | `SYNCSELFTEST_OK`, handshake time and heap low-water printed | The only check of mbedtls against the published vector. The host binds OpenSSL |
| W46 | Wallet > Pair a phone, scan the code, `--pair` | `OK paired`, the row says one more phone, and it survives a reboot | The rung. NVS `cpsync` |
| W47 | `--pair` with a code taken before **New code** was pressed | `blepush: handshake failed: wrong pairing code, or a different device`, and the attempt **spends the new code** too: a `--pair` with it right after reads `ERR no pairing code` | One attempt per code; a new code is a new secret. The device cannot see a wrong code at message 1 -- the psk enters at message 2 -- so it answers `NX2` and the laptop is the one that fails (`SyncChannel.h`, "Why the pairing is stored on the first sealed frame"). Corrected 2026-11-29; the row used to expect `ERR no pairing code` |
| W48 | Wait 90 s on the pairing screen, then `--pair` | The QR leaves the panel; `ERR no pairing code` | The code dies on the clock |
| W49 | `--wallet-tree` from a paired laptop, wallet list up, accept open | Every file `OK <bytes> <crc32>`, the list reloads, the document opens | The rung for transfers |
| W50 | The same push from a laptop that never paired (move `~/.config/explorink/sync-channel.json` aside) | `blepush: not paired with this device`, or `ERR not paired` with a fresh key | A stranger gets no session |
| W51 | A plain `blepush.py` of a wallet asset on the wallet screen | `ERR sealed frames only` | No unsealed path to the wallet |
| W52 | A sealed push while a document is open | `ERR wallet busy` | Nothing rewrites the list under a document being read |
| W53 | A plain wallet asset pushed on the map | `ERR not paired`; a plain non-wallet file on the map still lands | T-2097 rule 1 for the map; tiles untouched |
| W54 | A push of more than 120 s, accept open, no button pressed during it | Completes; the wallet is still unlocked afterwards, and the accept is closed | **Regression.** A 585 KB push died with the key on the pairing screen before `service()` touched the session. Since T-2097 the pairing screen takes no push, so the case moved to the list |
| W55 | Accept closed (fresh visit to the list), `--wallet-tree` | `ERR not accepted`, nothing on the card changes | T-2097: unlocking is not accepting |
| W56 | Select **Receive documents**, then `--wallet-tree` | Row reads "Receiving now"; every file `OK` | The accept is a deliberate act and it works |
| W57 | Right after W56, the same push again, no Select | `ERR not accepted`; the row reads "Off" again without a button press | It closes on its own when the sync it admitted ends |
| W58 | Accept open, open a document, push | `ERR wallet busy`; after BACK the row reads "Off" | Busy outranks not-accepted, and covering the list closes the accept |
| W59 | Accept open, select the row again, push | Row reads "Off"; `ERR not accepted` | The rider can take the yes back |
| W61 | Accept open, push, select the row again 20 s into it | `blepush.py` `ERR no session`; log `session ended under a transfer; dropping it`; the `.part` is dropped; row "Off" | A closed accept ends the sync now, not when the phone chooses to disconnect |
| W60 | A second OPEN under one accept, on a link that stays up | `ERR not accepted` | One accept, one sync, against a phone that never disconnects. **Host only** (`WalletAcceptTest`): `blepush.py` opens one session per connection, so no bench tool sends this yet |
| W68 | Accept open, `--wallet-tree` (DONE at the end, the default) | Last line `done: OK done`; log `accept closed: the sender said done`; row "Off" with no press, while the link is still up | T-2097 part 1: the honest sender's end closes the accept, not the disconnect after it |
| W69 | **Bench build** with a short cap (`PLATFORMIO_BUILD_FLAGS='-DWALLET_ACCEPT_CAP_MS=... -DWALLET_ACCEPT_CAP_GRACE_MS=...'`). Accept open, then `--no-done --repeat N --gap 5` until the cap passes, no button pressed. Then again with one button press half-way. Then one transfer `--trickle` slow enough to outlive cap plus grace | (a) the accept closes on the loop after the last transfer that began before the cap (that one finishes `OK`): log `the cap ran out`, row "Off", and the sender reads a sealed `ERR accept expired` -- the notice, or the BEGIN refusal (`the cap ran out; a new transfer refused`) if its BEGIN beat the loop. (b) the press moves the cap: the first refusal comes that much later. (c) the trickled transfer is cut at cap plus grace: log `the cap and its grace ran out`, `.part` dropped | T-2097 part 2, the defence. No frame extends it; only the rider does. The 30-minute number itself is host-tested (`WalletAcceptBound.*`); the bench build proves the mechanism |
| W70 | Accept open, `--no-done --hold 40` after a push | About 20 s after the last `OK`: log `accept closed: the sender went quiet`; the sender reads a sealed `ERR sync idle`; row "Off"; the link is still up | T-2097 part 3: the phone walked off, or forgot DONE |

## D. Reading (T-2094 and earlier)

| # | Scenario | Expected | Why it is here |
|---|---|---|---|
| W23 | Browse the list after a reboot and an unlock | The documents the manifest names | The manifest decrypts and parses |
| W24 | Open a document: fit, detail, 1:1, pan the window | Draws at every level | The windowed read's CTR offsets |
| W25 | Open a machine code full screen and scan it with a phone | Scans off the glass | The code path verifies its hash before drawing |
| W26 | A card whose manifest was made under a different key | One message: "Wrong key, or the wallet list was altered" | GCM cannot tell the two apart and the panel must not pretend it can |

## E. Known and accepted, not defects

- **`CMD:SCREENSHOT` is ungated in every build**, so a cable or a radio in range
  gets the panel -- which during enrollment is the finished pattern in one grab.
  Behaviour kept deliberately (a rider who cannot see the walk cannot repeat it).
  Tracked as T-2081. **Do not file it again**; check only that the doc and the
  comment still say what it costs.
- **`POST /upload` bypasses the sealer** (T-2103), so a wallet asset over Wi-Fi
  lands in the clear and the viewer refuses it. Expected today. When T-2103
  closes, it becomes a scenario here.

## Runs on hardware

One line per scenario per chip family, newest run only. A scenario with no S3
row and no C3 row has not run on that family.

### T-2097 re-run at `aae9769b`, after the review fixes, 2026-11-29

The review fixes (`e00fb4b7`..`aae9769b`: the two clock races, a sealed line
that could overtake a parked one, the status ring a disconnect could invert,
the map's unconditional flush) touch `BlePositionServer` and the map loop, so
this run covers the map as well as W68-W70. **X3** (`env:default`): elf
`c038ce21...`, boot log `0.2.3-dev-detached-aae9769b`. **`t5s3pro-b`**
(`env:t5s3pro`): elf `c9c8b948...`, plus a bench build with a 90 s cap and
60 s grace, elf `53fec677...`. All built on T15, verified booting `app0` by
`tools/flash.py`, archived as `docs/firmware-builds/2026-11-29-*-t2097-aae9769b-*`
in the parent repo. `t5s3pro-b`'s `mapGnssPosition` went 1 -> 0 for the map
rows and back to 1, read back `SETTING_OK:mapGnssPosition=1`.

| # | X3 (C3) | T5 S3 Pro (S3) |
|---|---|---|
| W68 | `done: OK done`; manifest `OK` at 139.171 s, `accept closed: the sender said done` at 139.193 s (22 ms); the list repainted at 141.2 s; link up until 154.2 s; row "Off" | manifest at 152.301 s, closed at 152.329 s (28 ms); repaint 154.3 s; link up until 167.4 s; row "Off" |
| W70 | last frame 190.908 s, closed 210.941 s (20.031 s); `ERR sync idle` | 20.001 s; `ERR sync idle` |
| Map tile push | `test/` path, a real 74,812 B `.tib`: `OK`, then a wallet file `ERR not paired`, then another tile `OK` | same, 14.5 KB/s |
| Tile-sync screen | wallet file `ERR not paired`; a tile `OK` | same |
| Cap, no press (bench) | -- | a transfer begun at 84.4 s finished at 90.36 s, closed 19 ms later, the next BEGIN read `ERR accept expired` |
| Cap, one press (bench) | -- | a press about 50 s in moved the close to 140 s after the accept (90.01 s after the press); `ERR accept expired` |
| Cap plus grace (bench) | -- | one 585 KB transfer at 0.1 s per chunk, cut at 150.031 s, `.part` dropped at 503,230 B; the sender read `ERR accept expired` (no frame was in progress) |

**What the map rows do not prove**: no status line parked in any of these
runs -- no `parked` line in either log, even with tile-sync asking a freshness
question over the command channel just before the push. So the in-order park
path and the generation counter ran on no board; the rows prove the direct
path and the unconditional flush are harmless. Settling the park path needs the
command channel holding the indication slot while a transfer answers.

**Found on the S3, not caused by this branch**: the NimBLE host task's
high-water mark was **76-88 B free of 4,096** after every sealed wallet
transfer, against 1,148 B on `9a63ef37` earlier the same day. The link negotiated MTU
517 this time and 256 then; with 231 B chunks under MTU 517 it was still 88 B,
and the function frames on the path are the same in both ELFs within 16 B
(`entry` sizes compared). So the MTU is the leading suspect, not proven -- the
map path at MTU 517 left 428-540 B. **Settled since (T-2116): not the MTU**;
one build left 60-64 B at both MTUs, and the fix is a 5,120 B host stack on
every S3 env (`map-memory.md`, "Measured: the S3 NimBLE host task stack in a
sealed sync").

### T-2097's bound, the whole suite, 2026-11-29

Branch `t2097-accept-bound`. **X3** (`env:default`, C3): `1cc3ee49` for most rows,
then `9a63ef37` (the close notice) for W55, W57, W68 and W70 again, and a bench
build of each head with a 90 s cap and 60 s grace for W69. **`t5s3pro-b`**
(`env:t5s3pro`, S3): `9a63ef37`. All verified booting `app0` by
`tools/flash.py`; archived in the parent repo as
`docs/firmware-builds/2026-11-29-{x3,t5s3pro-b}-t2097-accept-bound*`. Trees from
`walletgen.py --demo --panel x3` and `--panel t5s3` (849 KB and 912 KB), one with
`--code qr:...` for W25. The X3 was opened by `CMD:WALLETUNLOCK` except where a
row says buttons; the S3 by its pattern walked with `CMD:BUTTON` from Home. The
card read back over the web server (`GET /api/files`, `GET /download`) and
decrypted with K (`walletgen.py` `read_asset_file`, `decrypt_manifest`).

| # | X3 (C3) | T5 S3 Pro (S3) |
|---|---|---|
| W1-W4, W8, W9 | **not run**: each needs a board with no wrap or a pre-pattern wrap, which means erasing NVS on a provisioned bench board | not run |
| W5 | after a reset, Home > Wallet, the saved pattern walked with `CMD:BUTTON`: unlocked, `attempts=0` | unlocked by its pattern walked with `CMD:BUTTON` from Home |
| W6 | a mirrored legal 8-point walk: `unlock refused: wrong_pattern (1 failures)` | not run |
| W7 | a 4-point walk and Confirm: "Too short: 4 of 8 points" (since T-2121), `attempts=0`, no unwrap logged | not run |
| W9a, W9b | **not run**: each needs files removed from or put on the card | not run |
| W10 | list up, untouched: `wallet locked (idle)` 120 s after the last touch, `unlocked=0` | not run |
| W11 | **not run**: needs the power button; `CMD:BUTTON power` hangs an X3 (`device-test-protocol.md`) | not run |
| W12 | **not run**: destructive | not run |
| W13 | seven wrong walks (delay 8 s), reset by `esptool chip-id`, `CMD:WALLETUNLOCK` at once: `rate_limited attempts=7 wait_ms=8000`; the right walk after it reset the count to 0 | not run |
| W14 | every push `OK <bytes> <crc>` of the plaintext sent | same |
| W15 / W62 | card copy `EWA2`, `flags=05`, 16 B longer, header bytes 4..31 differ only at 20, `sha256Ok`, payload byte-identical to the 52,304 B sent | not run |
| W16 / W67 / W23 | after a reset and the walked pattern: the list, then the page drawn | the page drawn, fit 1,885 ms |
| W17 | one payload byte flipped, CRC honest: `ERR hash mismatch` | not run |
| W18 / W43 | `wallet/AC/AC930C2CED0BA1F6.DAT`: `OK`; the shard holds exactly `ac930c2ced0ba1f6.dat` | not run |
| W19 | `./`, trailing dot, trailing space: `ERR bad path` each | not run |
| W20 / W34 | locked, on the map: `ERR not paired` for an asset and for the manifest | not run |
| W21 | `flags` bit 0 set on a plaintext asset: `ERR already encrypted` | not run |
| W22 | 74,812 B to `test/` on the map: `OK` | not run |
| W24 | fit, detail 1584x1056, 1:1 2576x1819, panned down and across | not run |
| W25 | `Code >` drew a QR that `zxing-cpp` decoded off the framebuffer as the payload sent. **Not** a phone camera off the glass | not run |
| W26 | `manifest.enc` replaced over the web server by one sealed under a random key: "Wrong key, or the wallet list was altered"; the next sync installed over it | not run |
| W27 | `manifest.enc` on the card, no `manifest.json` | not run |
| W28 | `manifest.enc` decrypted with K: byte-identical to the JSON sent | not run |
| W29 | `manifest.enc` and `manifest.bak`, two installs of one JSON: same plaintext, different nonces and bytes | not run |
| W30 | 32,727 B: `ERR manifest too big`, `manifest is 32727 bytes, this device can seal at most 32726` at `begin` | not run |
| W31 | C3 cannot reach it | not run |
| W32 | `manifest.enc` deleted, `.bak` kept: "Previous list, last sync unfinished" | not run |
| W33 | the next sync: line gone, `manifest.enc` back | not run |
| W35 | 360 B of text: `ERR not a manifest` | not run |
| W36 | `formatVersion` 99: `ERR not a manifest` | not run |
| W37 | `manifest.enc`, `manifest.bak`: `ERR not a wallet file` each | not run |
| W38 | `MANIFE~1.JSO`: `ERR not a wallet file` | not run |
| W39 | leading space: `ERR bad path` | not run |
| W40 | `manifest.bak/<id>.dat`: `ERR not a wallet file`; `manifest.bak` is still a file, no directory | not run |
| W41 | `wallet`: `ERR not a wallet file` | not run |
| W42 | `x.dat`, and a shard that disagrees: `ERR not a wallet file` each | not run |
| W44 | 585,750 B push, `CMD:WALLETLOCK` 10 s in: `ERR encrypt failed`; `dc/` held only the earlier good copy, which drew at 1:1 afterwards | not run (no `WALLETLOCK` on an S3) |
| W45 | `SYNCSELFTEST_OK handshake_us=703527` | not built in |
| W46 | `--pair-image` of a fresh code: `paired`, "Paired phones: 1" (same laptop key, one entry); still 1 after a reboot | not run |
| W47 | see the corrected row: the laptop fails the handshake and the new code is spent | not run |
| W48 | a code 90 s old: `ERR no pairing code` | not run |
| W49 / W56 | 849 KB, 7.0-7.4 KB/s, every CRC `OK` | 912 KB, 7.0-7.2 KB/s |
| W50 | no key: `not paired with this device`; a fresh key with the device known: `ERR not paired`, and the accept stays open -- a stranger's OPEN does not spend it | not run |
| W51 | `ERR sealed frames only` | not run |
| W52 / W58 | `ERR wallet busy`; `accept closed: a screen covers the list`; row "Off" after BACK | same |
| W53 | plain wallet asset on the map: `ERR not paired`; a sealed frame there: `ERR bad opcode` | not run |
| W54 | two trees in one session, 232 s, no press: `done: OK done`, `unlocked=1 idle_left_ms=115020` | not run |
| W55 | `ERR not accepted` (both heads) | same |
| W57 | `ERR not accepted` (both heads) | same |
| W59 | `accept closed: the rider closed it`; `ERR not accepted` | not run |
| W60 | host only | host only |
| W61 | Select about 20 s in: `ERR no session`, `.part` dropped at 142,296 of 585,750 B | same, dropped at 139,986 of 585,750 B |
| W63 | the same asset pushed twice: two nonces, 0 equal 16-byte blocks, same plaintext | not run |
| W64 | a zero payload under the real header: `ERR hash mismatch` | not run |
| W65 | the card's `EWA2` copy pushed back: `ERR bad asset` | not run |
| W66 | **not run**: no manifest on this card names an `EWA1` asset | not run |
| W68 | `done: OK done`; `accept closed: the sender said done` 25 ms after the last `OK`, link up 15 s more; row "Off" with no press | same, 136 s for 912 KB |
| W69 | bench, (a) a transfer begun at 89.5 s finished `OK`, closed 4 ms after it, next BEGIN read `ERR accept expired` (on `9a63ef37`; `ERR no session` on `1cc3ee49`, which is why the notice exists); (b) a press at +48 s moved the close to 145 s; (c) one trickled transfer cut at 150.02 s, `.part` dropped at 445,137 B | not run: no bench build on an S3 |
| W70 | closed 20.03 s after the last frame; `ERR sync idle` on `9a63ef37` | 20.025 s; `ERR sync idle` |

**The USB hub dropped every board 19 times in about 100 minutes** (kernel
`usb 3-1: USB disconnect`). No board reset. What it cost: two button presses
and one screenshot lost, and twice after a reopen the board logged `serial head
byte 0x5B ([) ... draining it` -- a stray byte wedged `CMD:` for 5 s until the
firmware's drain cleared it. Where the stray byte comes from is not established.
A reopened handle once read nothing at all while the board was alive; only
closing and reopening the port from scratch brought the log back.

### T-2104 on both chip families, 2026-11-28

Firmware `t2104-frame-gate` `4c9c9159` (contains `t2104-key-copy`). Archived in the
parent repo as `docs/firmware-builds/2026-11-28-t5s3pro-b-t2104-frame-gate-testcmds-4-good`
and `...-x3-t2104-frame-gate-4-good`. Trees from `walletgen.py --demo` (the
`wallet-cardroot` copy, for `--panel t5s3`), cleartext, pushed with
`blepush.py --chunk 180 --address <board>`. Card read back over the web server
(`GET /api/files`).

**S3: `t5s3pro-b`, `env:t5s3pro` plus `-DENABLE_WALLET_TEST_CMDS=1`.** Unlocked with
`CMD:WALLETUNLOCK` and the board's pattern (parent repo, T-2108 entry). Both cores
run here, so this is the board where the gate and the key borrow can race.

| # | Result |
|---|---|
| W27 | `OK 2656 6913015b`, `sealed manifest installed` |
| W14 | `OK 64832 65814f29` |
| W17 | `ERR hash mismatch`; `wallet/51/` empty afterwards |
| W22 | plain file `test/t2104-w22.tib`: `OK 74812 37a63be3` |
| W44 | 585,750 B asset, `CMD:WALLETLOCK` 5 s into the push: `ERR encrypt failed`; `wallet/83/` empty afterwards, no `.part` |
| W20 / W34 | `ERR wallet locked` for an asset and for the manifest |
| gate | 585,750 B asset, `CMD:GOTO_WALLET` 5 s into the push: `transfer failed: screen closed`, no reset; `wallet/83/` empty afterwards |
| W23 / W16 | after a reboot and unlock, the list off the device-sealed manifest, then the W14 page drawn: FIT, 960x540, 1,581 ms |

**C3: X3, `env:default`.** Its wallet is locked and **nobody recorded its pattern**
(see W9a), so only the scenarios that need no key ran. The X3 dropped its USB link
once on the map, about 3 s after the frame was drawn, and a `CMD:` every 2 s kept
it up for the whole next run. The 10 MHz idle clock (every `CMD:` handler leaves
power saving) is the suspected cause, not a measured one. Opening the port resets
it, so one process holds the port for the whole run.

| # | Result |
|---|---|
| W20 / W34 | `ERR wallet locked` for an asset and for the manifest |
| W22 | `OK 74812 37a63be3` |
| gate | 74,812 B push, `CMD:BUTTON back` 5 s in: `transfer failed: screen closed`, no reset; no `.part` and no file afterwards |

**Then with a key, on `4b82ed08` (T-2112: `detach()` waits without a bound).**
The X3 was re-provisioned with `CMD:WALLETPROVISION ... force` (maintainer's call,
2026-11-28) and unlocked with `CMD:WALLETUNLOCK`.

| # | Result |
|---|---|
| W27 | `OK 2652 1d900447`, `sealed manifest installed` |
| W14 | `OK 52304 dbc8ea61` |
| W15 | the card's copy pulled over `GET /download` and decrypted with K and the content IV: payload byte-identical to the 52,272 B sent, `sha256[0:8]` matches the header, and only `flags` changed (`00` to `03`) |
| W44 | 585,750 B asset, `CMD:WALLETLOCK` 6 s into the push: `ERR encrypt failed`; `wallet/5a/` empty afterwards |
| gate | same asset, `CMD:BUTTON back` 6 s in: `transfer failed: screen closed`, no reset |
| W23 / W16 | the list, then the W14 page drawn: 792x528, 2,497 ms |

The same build on `t5s3pro-b` repeated W44 and the screen-close case with the
same results. Neither run logged `detach: frame still in flight`, so no frame
was inside for 500 ms when the screen closed.

### S3: `t5s3pro-b`, 2026-11-28 (T-2108)

`wallet-viewer` `46725470`, `env:t5s3pro` plus `-DENABLE_WALLET_TEST_CMDS=1`,
archived `docs/firmware-builds/2026-11-28-t5s3pro-b-t2108-s3-wallet-testcmds-4-good`
(parent repo). Wallet born on the device in T-2094, start cell 5. Tree from
`walletgen.py --demo --panel t5s3`. The card was read back over the web server
(`GET /api/files`, `GET /download`).

The first unlock was `CMD:WALLETUNLOCK`, because the card was empty (see
"Before you start"). After W27 put a `manifest.enc` on it, the board was
rebooted, `CMD:GOTO_WALLET` drew the gate, and **`press.py` walked the
board's pattern, seven presses plus confirm**: `unlocked=1`, `attempts=0`.
The pattern itself is in the parent repo's `docs/TODO.md`, T-2108 -- **never
in this repo**, which is public: a bench pattern is still a working unlock for
the board that carries it. W14, W17 and W43 ran under that key.

| # | Result |
|---|---|
| W27 | `OK 2653 0aad1c1b`, `WALLETSTATUS manifest=enc`. Card: `manifest.enc` (`EWM1`, container v2, no title in the clear) and `manifest.bak`, **no** `manifest.json`. Pushed a second time with the `t5s3` list; that is the `.bak` |
| W14 | `OK 64832 65814f29` -- the CRC of the plaintext sent. File on the card is the same length, header identical except `flags` `0b00` -> `0b11` (encrypted, IV from the content), 64,520 of 64,800 payload bytes differ (the rest is the 1-in-256 chance match) |
| W17 | One payload byte flipped (offset 1032, `ff` -> `fe`), CRC computed over the flipped file: `ERR hash mismatch`. Nothing at that name afterwards, no `.part` |
| W43 | Pushed as `wallet/EE/EE02ECE2653441F4.DAT`: `OK 259232 be0f85ae`. The wallet directory holds one `ee`, which holds exactly one file, `ee02ece2653441f4.dat`, 259,232 B, `flags` `0b11` |
| W16 | After the reboot and the button unlock, Select drew the device-sealed page: FIT, 960x540, 1,582 ms |
| W23 | The browse list off the device-sealed manifest: "T2108 bench, 1 page" |

**Seen on the way, not a scenario yet:** a push refused by the asset header
(`ERR wrong panel`, an `x4` asset) left an **empty shard directory** `6a/` on
the card. The begin ladder runs every refusal before
`ensureDirectoryExists()` (`src/activities/map/MapTransferReceiver.cpp`,
"Below every refusal"), but the header is checked on the first data chunk
(`src/activities/wallet/WalletAssetIngest.h`, `checkAssetForIngest`), after the
directory exists. Needs a key in the session to reach. T-2110.

Shots, 1:1, parent `docs/device-shots/2026-11-28-t5s3prob-wallet-*`.

### W9a on both chip families, 2026-11-28 (T-2109)

Branch `t2109-empty-card-gate` off `wallet-viewer`, firmware `8e519d10`.
`t5s3pro-b` on `env:t5s3pro` (no test commands), the X3 (`7c:e8:b1:6f:c2:9c`)
on `env:default`. Archived in the parent repo as
`docs/firmware-builds/2026-11-28-{t5s3pro-b,x3}-t2109-empty-card-gate-5-good-gate-on-empty-card`.

**How the card was emptied without deleting anything:** every file under
`/explorink/wallet` moved into a sibling `/explorink/wallet.t2109` over the web
server (`POST /mkdir`, `POST /move`; `/rename` takes files only), shard
directories left behind empty. SHA-256 of every file taken first
(`GET /api/hash`) and compared after the move back: all equal on both boards,
the sibling directory then deleted. `t5s3pro-b` reached the web server through
Home > File Transfer with `press.py`, because `CMD:GOTO_WEBSERVER` is a test
command.

| # | Board | Result |
|---|---|---|
| W9a | `t5s3pro-b` (S3) | Reboot, Home > Wallet by `press.py` (`down down down confirm`): **the gate**, cursor on the stored start cell 5. The board's pattern, seven presses plus confirm: unlocked, and the list says "No wallet on the card" |
| W9a | X3 (C3) | `WALLETSTATUS provisioned=1 manifest=none` after the reboot. Home > Wallet by `press.py` (`down down confirm`): **the gate**, cursor on cell 5. Not walked: nobody recorded this board's pattern, and a guess counts against the limiter (W12) |
| -- | `t5s3pro-b` | Files moved back, reboot, Home > Wallet: the gate again, over the restored `manifest.enc` |

**Not run:** the push half of W9a (a push accepted after the button unlock),
and W9b. The push path itself is the one W27 already ran under a key from
`CMD:WALLETUNLOCK`; the session key is the same object either way
(`KeyStore::tryUnlock()`). W9b needs a cleartext `manifest.json` written to a
provisioned board's card.

### T-2098 on both chip families, 2026-11-28

X3 (`env:default`) and `t5s3pro-b` (`env:t5s3pro`), branch `t2098-device-half`.
Numbers and the two bugs the boards found are in `sync-channel.md`, "On the
boards" and the two "Found on the board" sections.

| # | X3 (C3) | T5 S3 Pro (S3) |
|---|---|---|
| W45 | `OK`, 695-700 ms, heap 107.8 KB before, 105.4 KB minimum | not built in |
| W46 | `OK paired`, `Paired phones: 1` after a reboot | `OK paired` |
| W49 | 3 assets + manifest, 849 KB, 7.3 KB/s, document drew | 3 assets + manifest, 912 KB, 10.6-11.0 KB/s, document drew |
| W51 | `ERR sealed frames only` | not run |
| W52 | `ERR wallet busy` | not run |
| W53 | `ERR not paired`; a 28-byte plain file landed `OK` | not run |
| W54 | failed on the build before the fix (the reason it exists) | passed: last press at 206 s, push done at 318 s, still unlocked at 329 s |
| W47, W48, W50 | not run on a board; host-tested (`SyncChannelTest`) | not run |

### T-2097 on both chip families, 2026-11-28

**First run at `1cc5f4c4`**, before the review fixes. The table below is that
run; the re-run at the fixed head follows it. X3 (`env:default`, C3) and
`t5s3pro-b` (`env:t5s3pro`, S3), branch `t2097-accept`, both verified booting
`app0` by `tools/flash.py`. The X3 was
opened by `CMD:WALLETUNLOCK`, the S3 by its pattern walked with `CMD:BUTTON`.
Every row read off both the `blepush.py` reply and the `[WALLETLINK]` log, and
the row state off a screenshot of the panel.

| # | X3 (C3) | T5 S3 Pro (S3) |
|---|---|---|
| W55 | `ERR not accepted`; row "Off" | same |
| W56 | row "Receiving now"; 3 assets + manifest, 849 KB, 7.2-7.4 KB/s, every CRC `OK`; the new page opened afterwards | row "Receiving now"; 912 KB, 10.7-11.0 KB/s, every CRC `OK` |
| W57 | log `accept closed: the sync it admitted ended`, row "Off" with no press; the next push `ERR not accepted` | same |
| W58 | log `accept closed: a screen covers the list`; push `ERR wallet busy`; row "Off" after BACK | same |
| W59 | `accept open`, then `accept closed: the rider closed it`; push `ERR not accepted` | same |
| W54 | push ended about 143 s after the last press; `WALLETSTATUS unlocked=1` afterwards | push ended 120.5 s after the last press, list still up |

**Re-run at `4729115e`** (the head after three review rounds), both boards
reflashed and verified booting `app0`, archived as
`2026-11-28-*-t2097-accept-r3-4-good` in the parent repo. Same sequence, plus
W61:

| # | X3 (C3) | T5 S3 Pro (S3) |
|---|---|---|
| W55 | `ERR not accepted` | same |
| W56 | 849 KB, every CRC `OK`, row "Receiving now" | 912 KB, every CRC `OK`, row "Receiving now" |
| W57 | `accept closed: the sync it admitted ended`, row "Off" with no press; next push `ERR not accepted` | same, re-run once on its own: the first screenshot was taken about 100 ms before the repaint (see below) |
| W58 | `accept closed: a screen covers the list`; `ERR wallet busy`; row "Off" after BACK | same |
| W59 | open, then `closed: the rider closed it`; `ERR not accepted` | same |
| W54 | push ended about 164 s after the last press; `WALLETSTATUS unlocked=1 idle_left_ms=115057` | push ended about 136 s after the last press; list still up, accept usable afterwards |
| W61 | accept closed by Select 20 s into the push: blepush `ERR no session`; log `session ended under a transfer; dropping it`, `.part` dropped at 79,695 of 585,750 bytes; row "Off" | same, dropped at 196,980 of 259,232 bytes |
| W60 | host only | host only |

**The row repaints up to about 2 s after the close**, not at once: the close
lands while the HALF refresh for the arrived manifest is still on the panel
(S3, `accept closed` at 868.9 s, the "Off" frame at 870.7 s). A screenshot
taken right after `blepush.py` returns can still show "Receiving now". Wait a
few seconds before reading the row.

W54's margin is not a margin: `service()` touches the key on every loop while a
transfer is in flight, so the 120 s counts from the end of the push, not from
the last press. What the row proves is that a push longer than 120 s from the
last press finishes with the wallet still open.

**The laptop's USB hub dropped mid-push, twice.** Both times the whole
external hub re-enumerated with every board on it (kernel `usb 3-1: USB
disconnect`), and a serial capture died with `device reports readiness to read
but returned no data`. The boards did not reset (uptime continued) and the
pushes finished. Host side, cause not found; a capture across a long push
needs to survive a port that vanishes.

### T-2114 on both chip families, 2026-11-28

Branch `t2114`, code at `cea6c571`. X3 (`env:default`, C3) and `t5s3pro-b`
(`env:t5s3pro`, S3), both verified booting `app0` by `tools/flash.py`, archived
`docs/firmware-builds/2026-11-28-x3-t2114-x3-c-good` and
`2026-11-28-t5s3pro-b-t2114-s3-4-good` (parent repo). The X3 was opened by
`CMD:WALLETUNLOCK` (its K is known, parent `tools/devices.json`), the S3 by its
pattern walked with `CMD:BUTTON`. Trees from `walletgen.py --demo`, `--panel x3`
and `--panel t5s3` (the latter from the parent's `wallet-cardroot` copy, the
only one with that panel). The card read back over the web server in station
mode (`GET /download`): `CMD:GOTO_WEBSERVER sta` on the X3, Home > File
Transfer > Join a Network with buttons on the S3, where that command does not
exist.

| # | X3 (C3) | T5 S3 Pro (S3) |
|---|---|---|
| W66 | the T-2098 document (`EWA1`, content IV) drew on the new build | same, its own T-2098 document |
| W62 | 3 assets, every one `EWA2`, `flags=05`, 16 B longer than sent, bytes 4..31 but 20 as sent, 44..47 zero; **decrypted with K and the nonce, byte-identical** to the 585,718, 209,088 and 52,272 B sent | same header checks on 585,718, 259,200 and 64,800 B. No K off the board (born there, T-2094), so the bytes were proved through the panel instead: see W67 |
| W67 | after a reboot and an unlock, fit drew; detail and 1:1 drew, 1:1 window 792,499 panned clean | after a reboot and the pattern: **`CMD:SCREENSHOT` of fit byte-identical to the 64,800 B payload sent**; 1:1 window 960,469 of 2576x1819 byte-identical to the same window cut from the plaintext, first payload offset 151,138 (not 16-aligned) |
| W63 | same tree pushed twice: three new nonces, **0 equal 16-byte blocks** across 36,608 + 13,068 + 3,267 | same: 0 equal blocks across 36,608 + 16,200 + 4,050 |
| W65 | a pulled `EWA2` file pushed back: `ERR bad asset`, log `wallet ingest refused ...: bad asset` | not run (same header-only code) |
| W64 | a known plaintext under the card copy's prefix and version: `ERR hash mismatch`; the victim document still opened; the shard held one file of 52,320 B, no `.part` | not run |

**Re-run after four review rounds, 2026-11-29**, at `b5cb97f4` (the rounds
moved `readAssetHeaderBytes()` into a header-only template and routed both page
readers through `payloadOffset()`; nothing else in device behaviour). Archived
`2026-11-29-x3-t2114-final-x3-3-good` and `2026-11-29-t5s3pro-b-t2114-final-s3-b-good`.
X3: W67 fit framebuffer byte-identical to the 52,272 B sent; W62 three assets
`EWA2`, decrypted byte-identical. S3: fit, and 1:1 window 960,469,
byte-identical to the plaintext. **The build identity did not move**:
`esp_app_desc` still named the older describe and link time after an
incremental build, so the binary was identified by its `elf_sha256` and by the
round's new log strings in the ELF.

**Third environment, `env:x4pro`, 2026-11-29**, same head (`f500e606`, code as
`b5cb97f4`), Xteink X4 Pro `b8:1f:3f:d4:89:bc`, archived
`2026-11-29-x4pro-t2114-final-x4pro-f-good`. Nobody had recorded this board's
pattern, so its wallet was cleared by the maintainer's choice: NVS saved first
(parent `~/.config/explorink/bench-wallets/`), `esptool erase-region 0x9000
0x5000`, the card's `manifest.enc` and `manifest.bak` renamed `*.before-t2114`
over the web server. The gate then offered setup and the board enrolled with
`CMD:BUTTON` alone (pattern in parent `tools/devices.json`). Laptop paired by
`blepush.py --pair-image`. Tree from `walletgen.py --demo --panel x4`.

| # | X4 Pro (S3, 800x480) |
|---|---|
| W62 | 3 assets `EWA2`, `flags=05`, 16 B longer than sent, bytes 4..31 but 20 as sent, 44..47 zero. K born on the board, so proved through the panel: fit 48,000 B, detail window 0,480 of 1600x960, 1:1 window 800,619 of 2576x1819, **each byte-identical** to the plaintext |
| W67 | after a reboot and the pattern: fit and 1:1 window 800,619 byte-identical |
| W63 | same tree pushed twice: new nonces, **0 equal blocks** across 36,607 + 12,000 + 3,000 |
| W64 | known plaintext under the victim's header: `ERR hash mismatch`; the victim's fit still byte-identical |
| W65 | a pulled `EWA2` file pushed back: `ERR bad asset` |
| W66 | not run: the old K went with the NVS wipe |

One crash on the way, **not T-2114's**: the first wallet entry after a reboot
panicked in `ipc0` while `NimBLEDevice::init()` brought the controller up, with
`Stack canary watchpoint triggered (ipc0)`. The same entry after the next boot
was clean. That is T-2086 / BUG-039 (parent `docs/crashes/2026-11-29-x4pro-ipc0-stack-canary/`).

**A trap the S3 run paid for.** After the second push the S3 ignored every
`CMD:` while its `[MEM]` heartbeat kept printing -- the "reads like a hung main
loop and is not one" state (`power-management.md`). `esptool --no-stub chip-id`
for a hard reset, then **one** command within 3 s of boot, brought it back
(parent `docs/synchro.md`, "One stray byte wedges `CMD:`").

### T-2113 on both chip families, 2026-11-29

Branch `t2113-wallet-exposures` at `01d9cf5d`. X3 (`env:default`, C3) and
`t5s3pro-b` (`env:t5s3pro`, S3), both verified booting `app0` by
`tools/flash.py`; archived in the parent repo as
`2026-11-29-x3-t2113-x3-0-good` and `2026-11-29-t5s3pro-b-t2113-t5b-0-good`.
Both opened by walking the pattern with `CMD:BUTTON`. Read off the serial log,
`blepush.py`'s replies and screenshots at 1:1.

| # | X3 (C3) | T5 S3 Pro (S3) |
|---|---|---|
| W71 | unlocked, BACK at 47.03 s, map open: `wallet locked (idle, off the wallet screens)` at 167.08 s (120.04 s); `WALLETSTATUS unlocked=0`; Home > Wallet then drew the gate | BACK at 121.88 s, then Explore, which stopped on GNSS acquire (`mapGnssPosition` on): same log line at 241.92 s (120.04 s); Home > Wallet drew the gate |
| W10 | list up, last press 53.82 s: `wallet locked (idle)` -- the screen's own clock, not the main loop's -- at 173.86 s, then Home | viewer up: `wallet locked (idle)` about 120 s after the last press, then Home |
| W72 | the same 3-asset tree pushed twice: every asset and the manifest `OK`, no `ERR`, no `old copy is still at`; the document drew afterwards. A 20 KB `test/t2113.bin` pushed twice from the map, different CRCs, both `OK` | the same tree twice: all `OK`, no aside log; the document drew afterwards |
| W54 | second push: 121 s from the accept press to the end, key still held | second push: 144 s from the press to the end, key still held |
| W57 | `accept closed: the sync it admitted ended` after each push | same |
| map refusal | a wallet asset pushed plain from the map: `ERR not paired`; sealed: `ERR bad opcode` | not run |

**Not run in this pass**: W1-W9b, W11-W53, W55, W56, W58-W70, and the tile-sync
screen's `not paired` refusal. The card listing was not read either -- no
command lists files -- so "no `.old` left" rests on the receiver's log, which
names a leftover aside when step 3 fails. The failed rename itself is host-only.
The C3 crash report's new format is unseen: no board panicked.

**Host task stack at `done`**: X3 772 B free on the first push, 644 B on the
second; S3 136 B every time. Other sessions' S3 logs on `wallet-viewer` builds
show 124-136 B, so this is not obviously new, but nobody built the base in the
same hour to compare. 136 B is close to the 32 B the S3's end-of-stack
watchpoint guards.

**Two run traps, both host side.** The USB hub dropped all boards three times
(`usb 3-1`, GenesysLogic `05e3:0610`). The first two drops reset both boards,
because the capture had set `dtr`/`rts` low and every reopen passed the reset
pattern; with pyserial defaults the third reopen left them running
(`../../../docs/device-test-protocol.md`, the trap table). After it the X3
answered no `CMD:` and printed nothing until a DTR/RTS pulse; the S3 dropped one
press and one screenshot request, then caught up.

## What no scenario here reaches

Say so in a report rather than implying coverage:

- **A wallet locking during a transfer.** Locking needs the serial console,
  opening the port resets the board, and the reset ends the transfer. Covered by
  a host test and by reading `Session::clear()`, nothing else.
- **The gate's own touch boxes** in `TOUCH_ANYWHERE` (T-2102). No board here
  draws them.
- **An unreadable card at runtime**, and a failed NVS write. Both are error
  branches no bench has reached.
