# The sync channel: who may push a document to the device

T-2098. **Step 1, the decision: accepted 2026-11-28** (QR in place of a compared
number, with the three conditions below). **Step 2, the device half: built
2026-11-28, host-verified, not yet run on a board** -- "Step 2: the device half,
as built" at the end of this file. The plan is `../../../docs/tasks/T-2098.md`
in the parent repo.

## The problem in one paragraph

Since T-2095 the phone sends **plaintext** wallet documents and the device
seals them. They cross BLE with no pairing and no bonding
(`lib/BlePositionServer/src/BlePositionServer.cpp`, the
`setSecurityAuth(false, false, false)` call in `begin()`) or cleartext HTTP
(`docs/android-wallet.md` 14.13 in the parent repo). Anyone in radio range can
read a passport off the air, and anyone in range can push one in. Three other
open tasks need that same stranger: T-2113 item 1 (push while the map is open),
T-2114 (keystream residue from a chosen IV), T-2103 (`POST /upload` and WebDAV
reach the card with no wallet gate).

## Decision in short

1. **Our own layer, not BLE pairing.** BLE LE Secure Connections is in the stack
   and works, but it covers one of the two transports and binds to the phone,
   not the app. Measure 1 of `wallet-provisioning.md` (parent repo, "The
   transport is the thing to protect now", accepted 2026-11-26) already asks for
   one mechanism over both transports that does not depend on the phone's
   Bluetooth stack.
2. **The handshake is Noise, one pattern: `Noise_IK_25519_AESGCM_SHA256`**, plus
   its `psk2` variant for the first meeting. Named, specified, with published test
   vectors, and the same shape WireGuard uses. Every primitive it needs is
   already compiled into both chip families.
3. **A phone is paired once, by scanning a QR code off the panel.** The QR holds
   the device's public key and a one-time 256-bit secret. **This replaces "a
   number compared on both ends"**, which the plan asked for. Why a bare number is
   not safe without extra machinery is below; it is the one point here the
   maintainer has to accept or reject.
4. **Each sync is a fresh Noise session** between two keys that already know each
   other. The session key is not K, never touches the card, and dies with the
   sync.
5. **The channel carries wallet transfers and their replies, nothing else.**
   Tiles, position and the `CMD:` grammar stay as they are. T-222 owns the
   grammar question.
6. **It lives on the wallet screen, never the map.** Its state is created and
   wiped there, and the map refuses a wallet path outright (T-2097). Pairing, the
   gate and accepting a transfer stay three separate acts.

## Question 1: BLE pairing, or our own layer?

### What the pinned stack actually offers

Read off the disk 2026-11-28, not searched:

- **NimBLE has LE Secure Connections with numeric comparison.** The IO-capability
  table in `NimBLE-Arduino/src/nimble/nimble/host/src/ble_sm_sc.c`
  (`ble_sm_sc_init_ioa`) picks `IOACT_NUMCMP` for a DisplayYesNo device against a
  phone, and the pinned NimBLE-Arduino 2.5.1 (our fork, commit `63d8732`) exposes
  it as `NimBLEServerCallbacks::onConfirmPassKey()` plus
  `NimBLEDevice::injectConfirmPasskey()` (`src/NimBLEServer.h`,
  `src/NimBLEDevice.h`). The device panel shows six digits, a button confirms.
- **SC is compiled in, legacy is compiled in too, SC-only is off.**
  `CONFIG_BT_NIMBLE_SM_SC=1`, `CONFIG_BT_NIMBLE_SM_LEGACY=1`
  (`NimBLE-Arduino/src/nimconfig.h`), and `CONFIG_BT_NIMBLE_SM_SC_ONLY=0` in the
  prebuilt `framework-arduinoespressif32-libs/esp32{c3,s3}/sdkconfig` (read
  2026-11-28; that directory is rewritten by whichever build ran last, see
  `build-environments.md`). Using LESC would mean turning SC-only on, or a
  legacy-pairing downgrade stays open.
- **The bond table is sized for zero use.** `CONFIG_BT_NIMBLE_MAX_BONDS=1` in
  `platformio.ini`, with a comment saying the table is dead because nothing bonds.
  Several phones per device means raising it.
- **LESC numeric comparison carries a commitment.** The responder sends a confirm
  value before its nonce (`ble_sm_sc_confirm_exec()` in `ble_sm_sc.c`). That
  commitment is what makes six digits enough. Remember it for question 3 of the
  pairing below.

### Why not use it

1. **It covers BLE only.** The Wi-Fi path (HTTP to the device's softAP,
   `android-wallet.md` 14.13) needs a second mechanism. Two mechanisms means two
   things to get right and two things to audit, and step 4 of the plan would have
   to invent the second one anyway.
2. **It binds to the phone, not to our app.** A bond is a property of the phone's
   Bluetooth stack. Any app on that phone with `BLUETOOTH_CONNECT` reaches the
   encrypted characteristics without a prompt. Our own layer keeps the key in our
   app's storage.
3. **The phone app never sees the number.** On Android the comparison dialog is
   system UI; reading or confirming the number from an app needs
   `BLUETOOTH_PRIVILEGED`, which a store app cannot get. So the app cannot word the
   prompt, cannot tie it to "pair for the wallet", and cannot tell a pairing for
   the map from one for documents. iOS behaves the same way: CoreBluetooth starts
   pairing on its own when an encrypted characteristic is touched. **[open --
   read off platform documentation from memory, not re-checked this session.]**
4. **It changes the position channel's world.** The map's writes must keep working
   on a phone that never paired (plan invariant 6). Per-characteristic
   `READ_ENC`/`WRITE_ENC` flags would allow that, but every phone that pairs for
   the wallet then also carries a bond for the map link, and a bond gone stale on
   one side (re-flash, forget on the phone) is a known source of reconnect
   failures we do not have today.
5. **Pairing-method confusion is a published attack class** against Bluetooth
   numeric comparison and passkey entry ("Method Confusion Attack on Bluetooth
   Pairing", IEEE S&P 2021). Named here as a lead, not re-read this session.

What it would have bought: no code of ours in the crypto path, and no new
library on either side. That is real and it is why it was read first. It does not
outweigh 1 and 2.

### The standard systems made the same call

- **Matter** commissions over BLE or IP with the same session layer on both: a
  PAKE on a setup code for the first meeting (PASE), certificate-based sessions
  after (CASE). Its BLE link stays unencrypted at the link layer.
- **HomeKit Accessory Protocol**: pair-setup once with a code, pair-verify with
  long-term keys per session, same over BLE and IP.
- **Wi-Fi Easy Connect (DPP)**: a QR code carries the device's public key, which
  is what option 3 below does.
- **WireGuard**: `Noise_IKpsk2` between keys that already know each other.

None of them uses link-layer pairing as the security of the payload. All four are
from specification knowledge, not a document re-read this session.

## The handshake: Noise IK, with a psk for the first meeting

**Do not compose ECDH, a KDF and GCM by hand.** The plan's rule, and the reason
for a named pattern. Noise is a framework spec with fixed patterns, a fixed
transcript hash, fixed nonce rules and published test vectors (the cacophony and
noise-c vector files). Implementing it from the spec and passing those vectors is
implementing a standard, not inventing one.

The pattern, `Noise_IK_25519_AESGCM_SHA256`:

```
<- s                      (device's static key, known in advance)
...
-> e, es, s, ss           (phone: ephemeral, then its own static, encrypted)
<- e, ee, se              (device: ephemeral)
```

Why IK and not KK: with KK the device has to know which phone is calling before
the first message. With IK the phone's static key arrives inside message 1,
encrypted, and the device looks it up in its pairing table. Several paired phones
cost nothing extra. WireGuard picks IK for the same reason.

Why AESGCM and not ChaChaPoly: `CONFIG_MBEDTLS_CHACHA20_C` and `POLY1305_C` are
**off** in both prebuilt sdkconfigs, `CONFIG_MBEDTLS_GCM_C=y` is on, and the wallet
already runs AES-GCM. Curve25519 is on
(`CONFIG_MBEDTLS_ECP_DP_CURVE25519_ENABLED=y`), so is `CONFIG_MBEDTLS_HKDF_C`.
mbedtls on disk is 3.6.5
(`framework-espidf/components/mbedtls/mbedtls/include/mbedtls/build_info.h`).
Nothing new is linked on the device.

Each sync gets two fresh ephemerals, so:

- **The session key is new per sync** and dies with it (plan invariant 1).
- **A recorded sync cannot be replayed**: the device's ephemeral differs every
  time, so a replayed message 1 produces a different session key and the
  recorded transport messages fail their tag (invariant 4). Inside a session, the
  Noise nonce counter rejects a reordered or repeated frame.
- **Forward secrecy**: a later dump of either static key does not open a recorded
  sync.

## Question 2: what is paired -- a phone, or a session?

**A phone, once. A session per sync.** The rider confirms once.

### Pairing: the QR code

1. On the wallet screen the rider chooses "pair a phone". The device makes a
   random 32-byte secret, keeps it in RAM only, and draws a QR code holding:
   `EXPLORINK1:` (the format version) and Base45 of the device's static public
   key (32 bytes) and the secret (32 bytes): 107 characters, a version 5 code at
   error correction M, 37x37 modules (`SyncChannel.h`, "The QR payload").
2. The phone scans it. The app already decodes QR with zxing
   (`android`, `wallet/CodeReader.kt`); a still from the system camera intent is
   enough, no camera library added.
3. The phone runs `Noise_IKpsk2_25519_AESGCM_SHA256`, psk = the secret. Only a
   phone that saw the panel knows it. The device accepts **one** attempt per
   code, only while the screen is open, then forgets the secret either way.
4. On success the device stores the phone's static public key in its pairing
   table in NVS and the screen says "paired". The phone stores the device's public
   key and its own private key.

### Why not a six-digit number to compare

A Noise handshake followed by "compare these six digits" is broken without more
work. A man in the middle runs two handshakes and picks his own ephemeral key
**after** seeing the others. He can grind it, about a million tries, until both
sides show the same six digits. LESC closes this with the commitment above;
ZRTP closes it with a hash commitment. Adding a commitment to Noise is composing a
protocol by hand, which is the thing the plan forbids.

The other named answer is a PAKE on a code typed into the phone (Matter's
SPAKE2+, Thread's EC J-PAKE). `CONFIG_MBEDTLS_ECJPAKE_C=y` is on in both
sdkconfigs, so the device half exists. **Against it**: mbedtls's EC J-PAKE speaks
the TLS extension encoding, the phone side would need a library that matches that
encoding byte for byte, and that interop is untested **[open]**. Kept as the
fallback if QR scanning fails in practice (glare, a phone with a broken camera).

The QR needs no secret to be short, so there is nothing to grind and nothing to
brute-force offline. Plan invariant 3 changes from "the number is compared on both
ends" to "**the code is only on the panel, and only a phone that read it can
pair**". The rider's yes on the device is opening the pairing screen.

### Three conditions on the QR, added by the supervisor 2026-11-28

Accepted, with these, because without them the pairing rests on a value that is
easier to take than it looks:

1. **The QR is a secret while it is on the panel, and `CMD:SCREENSHOT` is
   ungated in every build** (T-2081). A cable, or a radio in range, reads the
   framebuffer and gets the code with no camera and no line of sight. So: one
   attempt, one code, dead when the pairing screen closes, and dead after a
   short timeout even if it stays open. Never redrawn with the same secret.
   Write that in the screen's code as the reason, not just in this doc.
2. **The phone cannot scan today.** `wallet/CodeReader.kt` on `feat/wallet`
   decodes an image with zxing, and the app holds **no `CAMERA` permission** at
   all (checked 2026-11-28 against `app/src/main/AndroidManifest.xml`). A camera
   intent returns a still and needs no permission, which is the cheap path, but
   it is still new phone work and a new iOS question. Price it in T-174 rather
   than discovering it there.
3. **Say what happens when scanning fails.** Glare on e-ink, a cracked lens, a
   phone the rider will not grant the camera to. Either the J-PAKE fallback below
   is built, or the device says plainly that a camera is required to pair. One of
   the two, decided, not left open.

### Phase 1 is the QR, not a typed PIN

The maintainer asked whether a PIN could come first and the QR second
(2026-11-28). **It is the other way round, and the reason is arithmetic rather
than taste.**

- **A typed short code is not a psk.** In `Noise_IKpsk2` the psk is mixed into
  the transcript, so somebody who records one handshake can test psk guesses
  **offline**. Eight digits is 10^8 tries on a laptop. The one-attempt rule above
  limits *online* guessing and does nothing about that.
- **A short typed secret is exactly what a PAKE is for** -- SPAKE2+ or EC
  J-PAKE, named above. That is the bigger build, not the smaller one: the device
  half exists (`CONFIG_MBEDTLS_ECJPAKE_C=y`) and the phone half is an untested
  interop against mbedtls's TLS-extension encoding.
- **A 256-bit secret needs no PAKE**, which is what makes the QR the *cheap*
  first phase.
- **And the device half of the QR already ships.** `QrUtils::drawQrCode()` draws
  the Wi-Fi join code on the AP screen today
  (`src/activities/network/CrossPointWebServerActivity.cpp`, the `WIFI:T:nopass`
  payload). The panel work is a layout, not a feature.

So: **QR first.** A typed code is a later phase and arrives with a PAKE, if the
camera turns out to be a problem in the field.

### Where the keys live

- **Device static key and pairing table: NVS.** NVS is plaintext flash and
  `esptool` reads it -- the same boundary the wallet wrap lives on
  (`wallet-crypto.md`, "The threat boundary, first"). With the flash dumped, a
  thief can pose as this device to a paired phone, or as a paired phone to this
  device. Same out-of-scope line, same rule: no product text claims otherwise.
- **Phone static key: our app's private storage, Keystore-wrapped**, the same way
  `android-wallet.md` 16.2 stores data today. **[open]**: whether Android Keystore
  can hold an X25519 key and run the agreement itself at `minSdk 31`; if it can
  only from a later API level, wrap it like 16.2 does.
- **Forget**: the device can delete one pairing or all from the wallet screen
  without the phone. Forgetting the wallet (T-2099) wipes the pairing table and the
  device static key with it, so a device given away pairs with nobody (invariant
  5).

### Three acts, and they stay three

T-2097's rules (`docs/tasks/T-2098.md` in the parent repo, "What T-2097's rules
mean for this channel"):

1. **Pairing a phone**: once per phone, this task.
2. **Opening the gate**: the pattern, every time the wallet is used.
3. **Accepting a transfer**: the rider says "receiving now" on the wallet
   screen, T-2097.

None implies another. A paired phone is not an unlocked wallet; an unlocked
wallet is not an accepted transfer. The channel only answers "is this a phone the
rider paired". A sync runs when all three hold, and is refused otherwise.

## Where the channel lives: the wallet screen, not the map

**Today BLE is up only on the map and the tile-sync screen**
(`MapActivity.cpp`, `TileSyncActivity.cpp`, the two places that call
`BlePositionServer::begin()` and attach the transfer receiver), and every bench
recipe starts with `CMD:GOTO_MAP`. **The design does not depend on that.** T-2097
moves wallet ingest to the wallet screen; this channel is built for that state:

1. **The channel is bytes in, bytes out.** It does not know which screen started
   the BLE server or whether the carrier is GATT or HTTP. It attaches to the
   transfer `onFrame` hook (`BlePositionServer.cpp`) of whoever owns the server --
   after T-2097, the wallet screen.
2. **Its state is owned by the wallet screen and dies with it.** Device static
   key, pairing table and any handshake or session state are loaded in the wallet
   screen's `onEnter`, wiped in its `onExit`. Nothing of it exists on the map.
   Reason: the map draws from a heap whose largest free block is about 43 KB with
   BLE up (`map-memory.md`), and taking the wallet off that budget is half of why
   it moves.
3. **The QR for pairing is drawn on the wallet screen.** Not the map, not a sync
   screen.
4. **The map and the tile-sync screen refuse a wallet path outright** -- no
   session, no handshake, no "paired phone may". That refusal is T-2097's removal;
   this channel adds nothing to those screens.
5. **The position channel stays unpaired.** Showing the rider where they are
   never needs pairing.

**Consequence for step 2 of the plan.** The device half is host-testable on its
own (pure header in front of the receiver). On a board it needs a screen that owns
the BLE server and the channel at once -- that is T-2097's wallet-screen move. So
the on-board half of step 2 waits for that move, or for T-2097 to land its server
lifecycle first. **Do not bench it by parking the channel on the map** to get
around the wait: the instrument would then test a place the product refuses.

## Question 3: what the channel carries

**Wallet transfers, and only those.** In detail:

1. **Transfer frames to a wallet path** (`begin`/`chunk`/`abort` whose path is
   under the wallet tree) and **their status lines** (`RDY`/`OK`/`ERR`) travel as
   Noise transport messages, on the wallet screen only. There, a wallet-path
   `begin` outside a session is refused; everywhere else it is refused anyway
   (section above, item 4). The frames arrive on their own characteristic
   (`BlePositionServer.cpp`, the `onFrame` hook) and the receiver's decisions are
   a pure header since T-2106, so the channel layer sits in front of it and is
   host-testable.
2. **Tile transfers stay open, on the map and tile-sync screens.** Tiles are
   public data, and tile sync must keep working for a phone that never paired.
3. **The position channel and the `CMD:` grammar do not move.** What a stranger
   may still read or do through `CMD:` (position in `info`, `have`, `missing`) is
   T-222's audit. This task does not answer it by accident.
4. **The cable.** Transfer frames arrive through the BLE `onFrame` hook
   (`BlePositionServer.cpp`); a serial path for them was not found in this read,
   **[open]** until checked against `main.cpp`'s dispatcher in step 2. The wallet
   test commands (`CMD:WALLETPROVISION` and friends) build only with
   `-DENABLE_WALLET_TEST_CMDS=1` (`platformio.ini`, the comment above that flag);
   T-175 retires the provisioning path from the product.
5. **Wi-Fi.** The same Noise messages ride an HTTP body to one new endpoint. The
   bytes are identical, only the carrier differs. `POST /upload` and WebDAV `PUT`
   **refuse any wallet path outright** -- that closes T-2103 without waiting for
   the HTTP carrier to exist.

## The wire is a format, so it versions

The QR and the first handshake byte carry a format version. A device and a phone
of different versions refuse with a readable message; they never fall back to an
older or plainer mode. There is no unencrypted fallback (invariant 2).

## What this does to T-2114 and T-2113

- **T-2114**: a stranger can no longer push. The format fix still lands, because a
  paired phone with a bug must not be able to do it either.
- **T-2113 item 1**: a push while the map is open is refused outright once
  T-2097 lands; until then this channel does not touch the map. The idle-lock gap
  itself is closed by T-2113: with no wallet screen up, the main loop runs the
  same 120 s clock (`wallet-crypto.md`, "The key's lifetime").
- **T-2103**: closed by the wallet-path refusal in item 5 above.

## Costs and risks to measure before building

1. **Heap on C3, on the wallet screen.** A C3 running the frame-gate build was
   seen near 27.5 KB free. The Noise state itself is a few hundred bytes (keys,
   chaining key, hash, nonce -- from the spec, not measured); mbedtls X25519
   scratch during the handshake is the unknown. Measure on an X3 with the wallet
   screen owning BLE, not on the map and not by arithmetic (`CLAUDE.md`, "A flash
   or RAM cost is two builds").
2. **Handshake time on C3.** Two X25519 operations per side per sync. Measure.
3. **Flash cost.** Small, since every primitive is linked already. Two builds.
4. **The phone's Noise.** `noise-java` (MIT) exists but is old; a Kotlin port
   checked against the same vector files is the alternative. Either way the
   vectors run in both test suites, which is also the iOS contract.
5. **A sniff proves "nothing readable".** The instrument is a BLE sniffer (nRF52
   dongle with nRF Sniffer, or an Ubertooth). **None is on this desk** as far as
   `docs/` knows. Until one is, the claim is "verified on the host and by the
   tag failing on a tampered frame", not "verified on the air".
6. **Stack on the NimBLE host task -- measured 2026-11-29 (T-2116).** The
   channel runs inside the GATT write callback, so its handshake and every
   GCM open spend the host task's stack. The handshake is where an S3 adds
   the most over a C3: 2,796-3,116 B used on an X3 against 3,632-3,640 B on a
   T5 S3 Pro, and a sealed sync left an S3 60-68 B of 4,096. Every S3 env now
   runs that task at 5,120 B (1,084-1,088 B left, 1 KB of heap). Numbers,
   method and the frame-by-frame comparison: `map-memory.md`, "Measured: the
   S3 NimBLE host task stack in a sealed sync".

## Verification status

Steps 1's sections are **read off the code or the sdkconfig**, 2026-11-28, or
stated from protocol knowledge where marked. Step 2's section below is **built
and host-tested** (vectors, a second implementation, mutants); nothing in it has
run on a board yet. Platform claims marked `[open]` stay open.

## Step 2: the device half, as built

Branch `t2098-device-half`, off `wallet-viewer`, 2026-11-28.

### The files

| file | what |
|---|---|
| `src/activities/wallet/SyncNoise.h` | Noise IK and IKpsk2: the spec's CipherState, SymmetricState, HandshakeState, two token sequences. Primitives injected. |
| `src/activities/wallet/SyncChannel.h` | The channel: frame dispatch, pairing code lifecycle, phone table, sealed in and out. Pure. The wire format is its header comment. |
| `src/activities/wallet/SyncCryptoDevice.cpp` | The primitives on mbedtls. `CMD:SYNCSELFTEST`. |
| `src/activities/wallet/SyncPairingStore.cpp` | NVS namespace `cpsync`: `dev_sk`, `phones`. |
| `src/activities/wallet/WalletPairActivity.cpp` | The QR screen, opened from the last row of the wallet list. |
| `src/activities/wallet/WalletSyncLink.cpp` | The wallet screen's BLE owner: server, channel, sealed-only receiver. |
| `src/activities/map/MapTransferDecide.h` | `decideWalletGates`: a wallet target outside a sealed session is refused `not paired`. |
| `test/sync_channel/` | Host suite (OpenSSL), and `sync_channel_host` for the script below. |
| `scripts/sync_channel_phone.py` | A phone on Python `noiseprotocol`, driving `sync_channel_host`. |

### How the handshake was checked, since it is not a library

The plan allowed "a named implementation or a transcript-checked one". noise-c is
a framework (every pattern, three curves, its own crypto backends); we need two
token sequences over primitives already linked. So `SyncNoise.h` is the
transcript-checked option, and three independent things agree with it:

1. **The published vectors.** cacophony's `vectors/cacophony.txt` (Haskell,
   public domain) has exactly one vector each for `Noise_IK_25519_AESGCM_SHA256`
   and `Noise_IKpsk2_25519_AESGCM_SHA256`. Both match byte for byte, both roles,
   handshake hash and four transport messages
   (`test/sync_channel/SyncNoiseTest.cpp`). snow's and noise-c's vector files have
   no IKpsk2 over AESGCM/SHA256 (checked 2026-11-28).
2. **A second implementation, live.** `scripts/sync_channel_phone.py` pairs and
   syncs against the device's own `Channel` using Python `noiseprotocol` 0.3.1
   (MIT). Five scenarios, all pass.
3. **A mutant.** Dropping the psk-mode `MixKey(e)` -- the one line that makes
   IKpsk2 differ from IK at message 1 -- fails the IKpsk2 vector and one
   property test.

### Decisions step 2 had to make

1. **The pairing is stored on the first sealed frame, not on message 1.** In
   IKpsk2 the psk enters at message 2, so a valid message 1 proves nothing about
   the QR. The first transport message from the phone is the first thing keyed by
   the psk. The phone sends one inner byte, `0x30 PAIRED`; the device stores the
   key, answers `OK paired` sealed, and **closes the session** -- a sync is a
   separate `OPEN`, so pairing never leaves a transfer-capable session behind
   (three acts stay three).
2. **The code is spent by the first PAIR frame, malformed or not.** Otherwise a
   stranger could probe for free. It lives `kCodeLifetimeMs` = 90 s (a judgment;
   revisit after the first pairing on a real phone), dies when the screen closes,
   and `issueCode()` always draws a new secret.
3. **A frame that does not open ends the session.** A forgery, a replay, a
   desynchronised counter: on one ordered link with write-with-response there is
   no benign cause.
4. **`not paired` comes before `wallet locked`** in the receiver's ladder, so a
   stranger cannot learn whether the wallet is open.
5. **Four phones per device.** Full means no code is issued at all -- a code
   that can only end in "table full" is a secret on the panel for nothing.
6. **Forgetting.** On the pairing screen, RIGHT (the box furthest from "New
   code") asks "Forget N paired phones?" on a screen of its own -- the live code
   comes off the panel -- and OK forgets, BACK keeps. On the device alone. `KeyStore::forgetWrap()` forgets the table and the static key
   (invariant 5). Nothing calls `forgetWrap()` yet; T-2099 is the forget-the-wallet
   flow that will.
7. **When the phone cannot scan: refuse, plainly.** Phase 1 needs a camera. No
   J-PAKE fallback is built, for the arithmetic in "Phase 1 is the QR, not a typed
   PIN": a short typed code needs a PAKE, and the PAKE's phone half is an
   untested interop. If the field shows glare or a refused camera permission to be
   a real problem, the fallback is a later phase with its own plan. The app must
   say "pairing needs the camera" rather than offer a typed code that would be
   offline-guessable.
8. **Status lines grew to 128 bytes** (`BlePositionServer`, `kPendingStatusBytes`):
   a sealed line is `NXS ` plus base64 of up to 79 bytes, 112 characters.
   +128 B DRAM, two parking slots.
9. **The pairing screen has four outcomes, not two** (2026-11-30, T-2119). It
   draws the QR while a code is alive; "Checking the phone..." between the
   handshake (which spends the code) and the phone's `PAIRED`; "Phone paired" /
   "Send documents from the app" once `OK paired` went out; and "Code expired" only for a code
   that lapsed or a PAIR that failed. Before this a used code and a lapsed one
   were both "not alive", and the screen told the rider a pairing that worked
   had expired. The paired count cannot tell them apart -- a phone that pairs
   again leaves it unchanged (`PairedPhones::add`) -- so `WalletSyncLink` counts
   completed pairings itself, `pairingsLanded()`, from the channel's public
   replies only: an `NX2` answer to a PAIR arms it, and the next sealed frame
   answered `NXS` (every refusal on that path is plain `ERR`) counts. The
   channel itself is unchanged.

### What is wired and what is not

**Wired, 2026-11-28 (maintainer's call that day: the wallet screen brings BLE
up, so a laptop can deliver documents before the phone half exists).**

- **`WalletSyncLink`** (`src/activities/wallet/WalletSyncLink.cpp`) owns the BLE
  server while the **unlocked** wallet list is up. Every frame goes through
  `Channel::onFrame` first; a frame that opens inside a session reaches a
  `MapTransferReceiver` attached with `attachSealed()`, and every status line
  the receiver writes goes back through `Channel::sealLine()`, never plain.
  The pairing screen uses the same link, so a PAIR frame reaches the Channel
  that drew the code. It takes no transfer: opening it closes the accept.
- **Plain frames on the wallet screen**: `ERR sealed frames only`. Tiles have
  their own screens.
- **A viewer or code screen on top**: `ERR wallet busy`, so nothing rewrites the
  list under a document being read.
- **The map and tile sync**: the receiver is attached plain (`attach()`),
  `sealedSession` is false, and a wallet file is `ERR not paired`. Tiles and
  other files are unchanged.
- **The idle lock** is held off by a transfer in flight
  (`WalletSyncLink::service()` touches the session), on every screen that calls
  `service()`.
- **The explicit accept (T-2097).** See the next section.
- **The laptop is a phone.** `tools/blepush.py --pair` and `--wallet-tree` in
  the parent repo speak this channel (`tools/syncchannel.py`, Python
  `noiseprotocol`). The Android app does not yet (T-174), so **the current app
  cannot push documents on this branch**.

### The explicit accept (T-2097)

Act 3 of the three. A paired phone on an unlocked wallet still gets no sync
until the rider selects **Receive documents** on the wallet list. Rules in
`src/activities/wallet/WalletAcceptDecide.h`, host-tested in
`test/wallet/WalletAcceptTest.cpp`, wired in `WalletSyncLink.cpp`.

- **Off at start.** Every visit to the wallet list begins closed.
- **What is gated is OPEN**, the sync handshake. No session, no transfer frame.
  An OPEN with the accept closed answers `ERR not accepted`, plain. It is not
  `ERR wallet busy`: a sender must tell "ask the rider" from "the rider is
  reading something, wait". With a document or a code screen on top, `busy`
  wins, because the rider cannot see the row from there.
- **PAIR needs no accept.** Pairing is its own act, and the channel already
  refuses a PAIR with no live code on the panel. Leaving the pairing screen
  ends a pairing whose PAIRED frame has not arrived yet (`endPairing()`), so a
  pairing cannot complete from the list.
- **Closes on its own** when the sync it admitted ends -- the session that
  OPEN started ends: the phone sends DONE, the BLE link drops, or the session
  dies on a live link (a bad sealed frame, a PAIR, a forgotten phone) -- and,
  for a sender that never ends it, by the cap or by sender quiet ("How the
  accept closes", below). **One accept, one sync**, enforced and not only
  hoped for: a second OPEN under the same accept is refused even on a
  link that never drops (`gateFrame`'s `admittedSync`). A link that connected
  and opened nothing (a scan, a pairing) leaves it open.
- **Also closes** when a document, a code or the pairing screen covers the
  list, when the rider selects the row again, and with the screen. Closing ends
  a sync session already running (`closeAccept()`), so the next sealed frame
  reads `ERR no session`, and that frame also drops the transfer in flight and
  its `.part` (`onFrame`, on the host task, like a cut link). Until a frame or
  a disconnect arrives the receiver still reads active, so `service()` holds
  the idle lock off only while the session is alive too -- otherwise a phone
  that stops sending and stays connected would keep the wallet unlocked. At
  most one frame already opened on the host task can land after the close: the
  inner frame is handed to the receiver after the channel lock is released.
- **An accept nobody uses** ends with the wallet's idle lock (120 s), which
  leaves the screen and takes the link down. A transfer in flight holds that
  lock off (`WalletSyncLink::service()`), and T-2097's bound does not change
  that: each of its three parts closes the **accept**, which ends the session, and only then can
  the idle lock run. None of them expires the key under a transfer the session
  still carries.
- **The window is as long as the sync, up to the cap.** At the rates measured
  below, a 912 KB tree is about 85 s on the S3 and an 849 KB one about 2 minutes
  on the C3 (section "On the boards"). Do not sell the accept as a narrow window:
  it is consent, and its only defence is the cap. Anyone holding a paired
  phone's key can push for as long as the rider leaves it open, up to 30 minutes
  after the rider's last press plus one transfer's grace.
- **The row says which state it is in**: "Off. Select: allow one sync",
  "Receiving now, until the sync ends", "Pair a phone first" (no phone paired,
  Select does nothing), "Unavailable: no wallet key" (a cleartext wallet with
  no pattern browses with no key, and nothing could seal what arrives), or
  "Bluetooth did not start". A cursor on this row or on Pair a phone stays
  there when a sync changes the document count. The panel repaints when
  the sync closes the accept, so an "on" row never outlives it.

**Row order on the list**: the documents, then **Receive documents**, then
**Pair a phone**. A `CMD:GOTO_WALLET` item index still names the same document.
A `press.py` recipe that reached Pair a phone by counting rows needs one more
`down` than it did before T-2097.

### How the accept closes (T-2097)

"One accept, one sync" is one *session*, and only the sender ends a session.
Before T-2097 a paired phone that kept the link up and kept sending kept the
accept open and the wallet unlocked with no button pressed. **Decided
2026-11-28, maintainer: three parts, and not the manifest rule** -- send order
is the phone's policy, not a protocol guarantee, and T-174 may change it. Each
part has a different job. Rules and numbers in `WalletAcceptDecide.h`, the
marker in `SyncChannel.h`, host-tested in `WalletAcceptTest` (`WalletAcceptBound.*`)
and `SyncChannelTest` (`Done*`).

| Part | Job | Trigger | Number | Defence? |
|---|---|---|---|---|
| DONE, inner `0x31` | the normal end | the sender says the sync is over | -- | no: a sender that never sends it never sends it |
| Cap | the bound | time since the rider's **last button press** on the list | 30 min, then 10 min grace | **yes**: no frame moves it |
| Sender quiet | comfort | time since the last frame was **handled** | 20 s | no: a trickle of frames defeats it |

1. **DONE.** A sealed one-byte inner frame `0x31`. The device answers sealed
   `OK done` under the session, then ends it; the accept closes the way it
   closes for any admitted session that ends (`closesOnSessionEnd`). Log:
   `accept closed: the sender said done`. Anything after `0x31` in the same
   frame is ignored -- DONE is never the wrong reading of a frame that starts
   with it. In a pairing session it is `ERR pairing only`. A DONE sent mid-
   transfer ends the session under it, and the transfer and its `.part` go as
   for any session end. `tools/blepush.py` sends it after every sealed push
   unless `--no-done`.
2. **The cap.** Anchored at the Select that opened the accept and moved by any
   later button press on the wallet list (`WalletActivity::loop`,
   `noteRiderInput`). **Never by a frame**: a cap that traffic extends is the
   idle lock again, which a sending phone holds off for ever. Past the cap:
   - a sealed **BEGIN** is answered sealed `ERR accept expired`, the accept
     closes and the session ends. Checked after the frame opens, because the
     opcode is inside the seal;
   - a chunk of a transfer **already running** still lands: refusing a new
     transfer bounds the exposure without destroying a legitimate long sync;
   - once nothing is running, the accept closes (`the cap ran out`);
   - at cap plus grace the accept closes whatever is running
     (`the cap and its grace ran out`). That is the absolute ceiling, so one
     transfer trickled for ever is bounded too.
3. **Sender quiet.** No frame for 20 s after a sync was admitted closes the
   accept (`the sender went quiet`): the phone walked off with the link up,
   the app died, or the sender finished and forgot DONE. Counted from the end
   of the last frame's **handling**, and never while a frame is being handled,
   because the last chunk of a transfer holds its ATT write response for the
   whole CRC pass -- up to about 15 s for an 8 MB file
   (`MapTransferReceiver.cpp`, "30 s ATT transaction budget") -- and the sender
   cannot send while it waits. An accept opened and still waiting for the
   phone's OPEN is not "quiet"; that one is the idle lock's.

**Why 30 minutes.** At the rates measured below, a 912 KB tree is about 85 s
on an S3 and an 849 KB one about 2 minutes on a C3. A wallet of ten documents
is minutes, a slow link tens of minutes, and a rider who stays with the device
pushes the cap on with any button. A cap that halves a first sync gets turned
off. The grace is about 4.3 MB at the C3's 7.3 KB/s, far above any wallet asset.

**Why it is safe against the idle lock.** The cap and the quiet close end the
session; `service()` touches the key only while a transfer is active **and**
its session is live. So a bounded accept also stops holding the idle lock off,
and the key then dies in 120 s as it always has. There is still exactly one timer on the key.

**Two clocks written by two tasks.** The rider anchor is written on the
activity task, the frame anchor on the NimBLE host task, and neither under the
channel lock. An anchor can therefore be read as later than `now` -- on an S3
the tasks run at once, on a C3 the host task preempts -- and plain `now - since`
would wrap to about 4.29e9 and close a live sync as "quiet" or "cap". Every
elapsed time goes through `walletaccept::elapsedMs()`, which reads a negative
gap as 0 (host test `AnAnchorLaterThanNowIsJustNow`; a mutant back to plain
subtraction fails it). Found by review 2026-11-29, not on a board.

**Sealed lines leave in order.** A sealed status line carries the next Noise
nonce, so one sent before an older line reaches the phone undecryptable.
`BlePositionServer::sendTransferStatus()` used to indicate at once even with
older lines parked (indication slot busy), which could reorder the receiver's
own lines as well as the close notice. It now parks behind anything parked, and
`flushTransferStatus()` sends the queue in order. Review 2026-11-29; the
reorder itself was never seen on a board. Two things came with it. A disconnect
that zeroed the ring while a flush was mid-indicate could leave the tail ahead
of the head, after which every line read "full" and stale slots went out; a
generation counter now stops that flush from advancing the new ring. And a
screen that receives transfers must flush whenever the stack is up, so the map
now flushes unconditionally (a devel `CMD:BLE ON` under a GNSS map attached the
receiver while the flush was gated off).
**Still per producer only**: lines are sealed under the channel lock and sent
outside it, so a line the activity task seals (the close notice, or the
receiver's `ERR` from `abandon()` during `stop()`) and one the host task seals
can still be indicated in either order. The close notice is safe because the
session ends before the lock is released, so no later line can be sealed; the
`stop()` case is teardown, the link goes with it. And once a line parks, the
next ones wait one activity tick each in a two-slot ring: a burst of more than
two lines during a long map render drops the oldest, which for a sealed line
is a gap the phone cannot open past. `blepush.py` waits for `RDY` before the
chunks and for `OK` before the next begin, so it never makes that burst. The
tile app waits for `RDY` too, but after an abort it can owe one verdict while
the next begin goes out (`android`, `FilePusher.kt`, `owedVerdicts`): two lines
at most, exactly the ring's size. The app's wallet sync is T-174, unbuilt;
whether it keeps to two lines is for that task to show.
**One older window stays open**: the flush copies a parked line under the
mutex and indicates it outside, so a C3 activity task starved long enough for
a disconnect, a new connect and a subscribe can still send the old peer's line
to the new phone. The generation counter stops the ring from being corrupted
by it, not the send. A sealed line then fails to open under the new session's
keys and is dropped there. It needs hundreds of milliseconds of starvation, and
a re-check before `indicate()` would narrow it without closing it. Review
2026-11-29; never seen on a board.

**Open: 20 s may be short for a real phone.** Quiet counts the gap after OPEN
and between documents too. A phone that renders or encrypts a large document
between transfers, or that the OS throttles in the background, could pass 20 s
and see `ERR sync idle` in the middle of an honest sync. `blepush.py` never
comes near it. Measure the gap with the Android sender (T-174) before the
number is final; the maintainer's rule is "seconds, not minutes".

**What the host does not reach**: `WalletSyncLink` itself -- the cap refusal in
`handleFrame`, the notice in `service()`, the frame bracketing. It needs
NimBLE and FreeRTOS, the same gap T-2106 closed for the receiver. Only the rules
in `WalletAcceptDecide.h` are host-tested; the wiring is proven by W68-W70 on
the boards.

**A bench build may shorten the cap**: `WALLET_ACCEPT_CAP_MS` and
`WALLET_ACCEPT_CAP_GRACE_MS` through `PLATFORMIO_BUILD_FLAGS`, never in
`platformio.ini`. The `accept open` log line prints the three numbers, so a
capture says which ones ran.

**The device says why it closed.** When the cap or sender quiet closes the
accept under a live session, the device first sends one sealed line --
`ERR accept expired` for the cap, `ERR sync idle` for quiet
(`walletaccept::expiryLine`) -- then ends the session. Without it a sender
learns of the cap only from its next BEGIN, as `ERR no session`, which reads
like a broken session rather than "ask the rider again". Measured on an X3,
2026-11-29, on the build before the notice: `service()` closed the accept 3-4 ms
after the last transfer's final frame, so the sealed BEGIN refusal is reachable
only in a narrow race and the sender saw `ERR no session` every time. The
notice is skipped while the host task is inside a frame (only the absolute
ceiling can close then): the receiver may have sealed a status line it has not
sent, and a notice sealed after it but indicated first would reach the phone out
of nonce order.

**What none of the three solves**: a paired phone may ask again the moment the
accept closes, and the rider must press again. That is the point, not a gap.

**On the boards, 2026-11-29.** X3 (`env:default`, C3) and `t5s3pro-b`
(`env:t5s3pro`, S3), branch `t2097-accept-bound`, final head `9a63ef37`, both
verified booting `app0` by `tools/flash.py`. The cap was also run on an X3
bench build with `WALLET_ACCEPT_CAP_MS=90000`, `WALLET_ACCEPT_CAP_GRACE_MS=60000`.
Archived in the parent repo, `docs/firmware-builds/2026-11-29-*-t2097-*`.

| Part | X3 (C3) | T5 S3 Pro (S3) |
|---|---|---|
| DONE | `OK done`; `accept closed: the sender said done` 25 ms after the manifest's `OK`; link stayed up 15 s more; row "Off" | same; 4 files, 912 KB in 136 s |
| Quiet | closed 20.03 s after the last frame (log `20030 ms since the last frame`); sender read `ERR sync idle` at 20.0 s | 20.025 s; `ERR sync idle` |
| Cap, no press | bench: a transfer begun at 89.5 s finished `OK`; accept closed at 96.4 s, 4 ms after its last frame; the next BEGIN read `ERR accept expired` | not run: no bench build on the S3 |
| Cap, one press at +48 s | bench: closed at 145 s after the accept (96.9 s after the press), against 96 s with no press | not run |
| Cap plus grace | bench: one 585 KB transfer trickled at 50 ms per chunk, cut at 150.02 s after the press, `.part` dropped at 445,137 B | not run |
| A 232 s sync, no press | two full trees in one session, `done: OK done`, `unlocked=1 idle_left_ms=115020` afterwards | -- |

Heap with the wallet link up, unchanged by T-2097: X3 44.9 KB free, 40.9 KB
largest block; T5 S3 Pro 95.6 KB free, 55.3 KB largest. The S3 figure is below
the 109 KB / 65 KB of 2026-11-28 (table below); that drop is not this change's
(three atomics and two methods) and was not chased. Flash and RAM cost not
measured as two builds.

**Throughput on the S3 follows the MTU BlueZ picks**: 7.0-7.2 KB/s at MTU 256
in the `9a63ef37` run, 10.0 KB/s at MTU 517 in the `aae9769b` re-run the same
afternoon (`[BLEPOS] MTU now ...`). The laptop does not choose it.

**At MTU 517 the S3's NimBLE host task is nearly out of stack** during a
sealed sync: 76-88 B left of 4,096 (`host task stack free` on every `done`
line), against 1,148 B at MTU 256. Not this branch's code: the frames on the
path match the `9a63ef37` ELF within 16 B. **Settled since (T-2116): not the
MTU** -- one build left 60-64 B at both MTUs; the S3's frames are deeper on
the same path, and every S3 env now runs that task at 5,120 B
(`map-memory.md`, "Measured: the S3 NimBLE host task stack in a sealed
sync").

### Found on the board: the first code was too dense

The first build drew `EXPLORINK-PAIR:1:` plus 128 hex characters, 145 in all,
through `QrUtils::drawQrCode()`, whose length ladder jumps from version 4 to
version 10 at 115 characters: 57x57 modules, edge to edge on the panel. It
scanned, and the maintainer judged it too big and too busy (2026-11-28, X3).
Two causes, both ours: hex spends 5.5 bits of QR on 4 bits of key, and the
ladder overshoots. Now Base45 (RFC 9285), a short prefix, the version taken
from ISO/IEC 18004's level-M capacity table (`qrVersionForAlphanumericM`), and
modules capped at 8 px (`WalletPairActivity.cpp`): version 5, 37x37, about 300
px square. Nothing was taken out of the payload.

**A table and not a try-and-see loop**, because the QR library does not refuse
an overflow: `qrcode_initBytes()` computes its padding unsigned and draws a
corrupt code with no error (`QRCode/src/qrcode.c`).

### Found on the board: AES-GCM refuses NULL even at length 0

The first pairing on an X3 failed `ERR handshake`, every time, after about 1.4 s
-- the whole handshake's worth of X25519, so message 1 had opened and message 2
failed. Cause: ESP-IDF's hardware GCM returns `MBEDTLS_ERR_GCM_BAD_INPUT` when
`input` is NULL **before** it looks at the length
(`components/mbedtls/port/aes/esp_aes_gcm.c`, `esp_aes_gcm_update`), and message
2 carries an empty payload, so `SyncNoise.h` handed it NULL. OpenSSL accepts
NULL at length 0, so the host passed, and `CMD:SYNCSELFTEST` passed too because
the published vector's message 2 is not empty.

Fixed in `CipherState::encryptWithAd` (a one-byte dummy for an empty payload),
and **the host binding now refuses NULL the same way** (`SyncCryptoHost.h`) --
which failed 21 host tests before the fix. The lesson is the binding, not the
line: a host primitive more permissive than the device's hides a class of bug.

### On the boards, 2026-11-28

X3 (`env:default`, C3) and `t5s3pro-b` (`env:t5s3pro`, S3), branch
`t2098-device-half`. Archived in the parent repo,
`docs/firmware-builds/2026-11-28-*-t2098-*`. The laptop played the phone with
`tools/blepush.py` over BlueZ.

| | X3 (C3) | T5 S3 Pro (S3) |
|---|---|---|
| `CMD:SYNCSELFTEST` (IK vector through mbedtls) | `OK`, 695-700 ms, heap dip 2.3 KB, four runs | not built in (`ENABLE_WALLET_TEST_CMDS` is C3-only) |
| Device half of a real handshake, BLE up (`[WALLETLINK]` log) | 1.37-1.39 s | 1.68 s |
| Heap with the wallet link up | 45 KB free, 41 KB largest block | 109 KB free, 65 KB largest block |
| Pairing from the QR (`--pair-image`) | `OK paired`; survived a reboot (NVS) | `OK paired` |
| Sealed wallet tree (`--wallet-tree`) | 3 assets + manifest, 849 KB, every CRC confirmed, 7.3 KB/s at MTU 256 | 3 assets + manifest, 912 KB, 10.6-11.0 KB/s at MTU 517 |
| The document opens and draws afterwards | yes | yes |
| Plain push on the wallet screen | `ERR sealed frames only` | -- |
| Sealed push with a document open | `ERR wallet busy` | -- |
| Wallet file pushed on the map | `ERR not paired`; a plain file on the map still lands | -- |
| Pairing code drawn | version 5, 37x37, 296 px, decodes | same |

**The sealed path is faster than the plain one was**: 7.3 KB/s on the X3
against the 2.6-3.9 KB/s measured for plain pushes over BlueZ
(`docs/ble-map-transfer-protocol.md` in the parent repo). Not explained, and
not the channel's doing in any obvious way; the wallet screen requests no
relaxed connection parameters while a transfer runs. **[open]** -- compare on
one board, one MTU, plain against sealed.

The handshake costs about twice the self-test on a C3 (1.38 s against 0.70 s).
The self-test runs right after a `CMD:`, which lifts the CPU out of power
saving; the handshake runs on the NimBLE host task with BLE up. Not measured
further.

### The root's OK says what the card holds unsealed (T-2124)

**The rule.** After a root installs, the device answers
`OK <bytes> <crc32hex> unsealed <32 hex>` when its card holds a wallet file it
will not draw and a document still names. Otherwise it answers the old
`OK <bytes> <crc32hex>`, byte for byte. Code: `src/activities/wallet/WalletUnsealed.h`
(format and reasons), `WalletStore.cpp` `cardUnsealedFilter` (the walk),
`MapTransferReceiver.cpp` `reportUnsealed` (the reply).

**Why the device has to say it.** The phone resends an asset only when its
ledger for this board lacks it. Nothing on the wire ever took an asset back out
of that ledger: `ERR missing <id>` covers list pages and chunks. A card that
held the phone's own `EWA1` (Wi-Fi before T-2103), or a file from a card
reader, stayed refused for good while the phone said "Sent.".

**What counts.** An asset id a chunk in `m/` names, whose `.dat` is on the card
and fails `cardAssetNeedsResend()`: not sealed by this device
(`assetMayRestOnCard`, the card rule) or no readable header at all. After the
install's sweep, `m/` holds what the live root and its backup reach, so these
are files a document in the list uses.

**The walk starts at the chunks, never at the directory.** Assets are never
swept, so a card keeps the `EWA1` files of every deleted document. Measured on
the X3, 2026-12-02, at `bce2a0f6` (which scanned the directory): 295 `.dat`,
267 unsealed, 265 of them left by an earlier 50-document wallet. They set most
bins, and the phone resent seven good assets instead of the two staged ones --
in every session, because nothing removes an orphan. Walking the chunks, an
orphan is never opened.

**A named file that is absent sets no bin.** The deferred 1:1 level is named in
every chunk and often never sent. A bin set for it would drop the good assets
sharing it in every session.

**Where "a document uses it" is not exact.** `m/` matches what the roots reach
only after a sweep. A document deleted in this sync is still reached through
`index.bak`, so its bad files set bins once; the next root install sweeps them.
A sweep that keeps being skipped (no heap, a backup that does not read whole)
leaves orphan chunks in `m/`, and the files they name set bins until a sweep
runs. Both cost resends of good assets, never a wrong answer. A bad file the
phone will not send is the phone's to settle (parent repo
`docs/android-wallet.md`, 14.19, the mark).

**No SD open inside the parser.** The ids one chunk names are collected into a
heap table (256 raw ids, 2 kB) while it is parsed, and opened after. An open
from inside the parser's callback would stack SdFat on the JSON parser on the
NimBLE host task.

**Why a filter and not a list of ids.** A sealed status line holds 63
characters (`SyncChannel.h`, `kMaxStatusLineLen`). An asset id is 16. A list
fits three ids, and the case this exists for is a whole wallet. 128 bins of the
id's first byte (`& 0x7F`) fit any card in one line, ride the reply the root
already gets, and need no new frame and no state between frames. "OK 8192
ffffffff unsealed <32 hex>" is 58 characters (host test
`WalletUnsealed.TheLongestRootOkFitsOneSealedLine`).

**Why on the root and not a request of its own.** The phone sends the root at
the start of every Bluetooth sync, before any asset. A separate request would
cost a round trip and a frame type and would answer the same question at the
same moment. The phone that most needs the answer is the one that believes
everything is delivered, and the root is the only frame it sends then.

**What it costs.** Every root install parses every chunk in `m/` once more
(the install's own check parsed them already) and opens one header per named
asset. The receiver logs each run:
`unsealed walk: C chunks, N named, O opened, R to resend, walk ok, T ms`.
Both loops hand the CPU back every 100 ms. Two things only a board answers:
the time until the root's `OK` (the phone gives up after 30 s,
`WalletBleTransport.VERDICT_TIMEOUT_MS`), and the host task's stack margin
("host task stack free" on the same root's `done` line).

| board, env | card | walk | root `begin` to `done` | host stack free | before the change |
|---|---|---|---|---|---|
| X3, `default` | 5 documents, 2 staged `EWA1`, 285 orphans | 1 chunk, 15 named, 10 opened, 2 to resend, 403 ms | 1,124 ms | 1,368 B | 1,568 B (`92260579`) |
| X3, `default` | same, 10 staged `EWA1` | same shape, 10 to resend, 447 ms | 1,184 ms | 1,360 B | |
| T5 S3 Pro B, `t5s3pro` | 2 documents, clean | 1 chunk, 6 named, 4 opened, 0 to resend, 303 ms | 1,883 ms | 1,832 B | 1,912 B (same board, `t2124-wallet-full`) |

Measured 2026-12-02 at `9cc80239`, from the receiver's own log lines. Both
margins stay above 1 KB; the C3 lost about 200 B. `bce2a0f6`'s directory scan
over the X3's 295 files took 1,411 ms and is gone. `env:x4pro` built, not run
on a board.

**Host tests:** `WalletUnsealed.*` in `test/wallet/WalletIngestTest.cpp`.
**Mutants:** `test/mutation/t2124-unsealed.json`, 15/15 killed.

### What is still open

- **The phone.** T-174. Until then the laptop is the only sender, and the
  current app's wallet push is refused.
- **The explicit accept** (T-2097): built and run on an X3 and a T5 S3 Pro at
  `4729115e`, W54-W61 (`wallet-test-scenarios.md`, "T-2097 on both chip
  families"). Its bound (DONE, cap, quiet) at `9a63ef37`, W68-W70.
  `env:x4pro` built at `4729115e` and at `9a63ef37` (2026-11-29), never run on a board.
  The cap ran on a C3 bench build only; on an S3 only DONE and quiet ran.
- **A sniff.** "Nothing readable on the air" is shown by the host (every byte
  after message 1 is AEAD) and by the device opening only what the tag allows,
  not by a capture. No BLE sniffer on the desk.
- **Scanning with a real phone camera off the glass.** The code was decoded
  from the framebuffer (`CMD:SCREENSHOT`) by `zxing-cpp`, which proves the
  drawing, not glare or distance.

### Running it

```
cmake -S test -B test/build && cmake --build test/build --target SyncChannelTest sync_channel_host
test/build/sync_channel/SyncChannelTest
pip install noiseprotocol
python3 scripts/sync_channel_phone.py test/build/sync_channel/sync_channel_host
```

On a board (parent repo). Pairing, the board unlocked and on Wallet > Pair a
phone:

```
python3 tools/blepush.py --pair-image <screenshot.bmp> --address <board>   # or --pair '<QR text>'
```

Then back to the list, select **Receive documents** (the row says "Receiving
now"), and push. Without that step the push stops at `ERR not accepted`:

```
python3 tools/blepush.py --wallet-tree <walletgen --out dir> --address <board>
```
