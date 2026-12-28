#include "BlePositionServer.h"

#include <BoardConfig.h>

#ifndef FREEINK_CAP_BLE_PERIPHERAL
#define FREEINK_CAP_BLE_PERIPHERAL 0
#endif

namespace freeink {

BlePositionServer& BlePositionServer::getInstance() {
  static BlePositionServer instance;
  return instance;
}

}  // namespace freeink

#if FREEINK_CAP_BLE_PERIPHERAL

#include <Logging.h>
#include <NimBLEDevice.h>
#include <esp_system.h>  // esp_get_free_heap_size() -- the begin()/end() heap bracket below
// portMUX_TYPE / portENTER_CRITICAL, vTaskDelay / pdMS_TO_TICKS, and the
// semaphore API are all used below. On the device NimBLE-Arduino drags these
// in through Arduino.h, so the file built without naming them; nothing else in
// the firmware relies on that, and every other FreeRTOS user here includes
// them directly (src/activities/ActivityManager.h:3, lib/Xtc/Xtc.cpp:13).
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <host/ble_gap.h>  // ble_gap_conn_rssi() -- no NimBLEServer/NimBLEConnInfo wrapper exists for it

#include <cstdio>
#include <cstring>

namespace freeink {
namespace {

// Custom 128-bit UUIDs generated for this project (not an upstream FreeInk
// or Bluetooth SIG UUID) -- unique enough for a short-range, single-purpose
// link; the Android app must use these same two values.
constexpr const char* kServiceUuid = "5a1e6d00-73a4-4f1e-9b8f-2c6e1a8f0001";
constexpr const char* kPositionCharUuid = "5a1e6d00-73a4-4f1e-9b8f-2c6e1a8f0002";
// The command channel (P5). Same service, second characteristic -- a phone
// that already found the position service finds this one with it.
constexpr const char* kCommandCharUuid = "5a1e6d00-73a4-4f1e-9b8f-2c6e1a8f0003";
// The map file transfer channel. Same service again -- a phone that already
// found the position service has both of these with it, and the connection
// it is already holding for position updates is the one the file rides on.
constexpr const char* kTransferCharUuid = "5a1e6d00-73a4-4f1e-9b8f-2c6e1a8f0004";
constexpr const char* kTransferStatusCharUuid = "5a1e6d00-73a4-4f1e-9b8f-2c6e1a8f0005";
// The client half of the version handshake: the companion app writes what it
// is. Same service again, for the same reason the three above are -- a phone
// that found the position service has this with it. Custom because the
// standard service below describes a peripheral and is read-only by
// definition; the Bluetooth SIG has no characteristic for "the central tells
// the peripheral what it is".
constexpr const char* kClientInfoCharUuid = "5a1e6d00-73a4-4f1e-9b8f-2c6e1a8f0006";

// Device Information Service, Bluetooth SIG 0x180A, and the two characteristics
// of it this device answers: Firmware Revision String (0x2A26) and Model Number
// String (0x2A24).
//
// SIG-adopted rather than two more of our own UUIDs above, because the point of
// this half of the handshake is that it answers a stranger. nRF Connect,
// LightBlue and every other generic BLE tool render 0x180A with no knowledge of
// this project, so a rider reporting a problem can read the firmware version off
// their phone without our app installed. A custom UUID would show up as an
// unnamed blob of hex.
//
// Deliberately NOT advertised. The advertisement payload is already 21 of its 31
// bytes (see the scan-response comment in begin()), and nothing needs this
// before connecting: a central discovers services after the link is up.
//
// Manufacturer Name String (0x2A29) is the third of the usual trio and is left
// out on purpose. The model number below already names the hardware vendor, and
// the one honest value for "who made this device" is that vendor rather than
// us -- so the characteristic would either repeat the model or misstate whose
// hardware this is. Firmware revision plus model answers every support question
// this was built for.
constexpr uint16_t kDeviceInfoServiceUuid = 0x180A;
constexpr uint16_t kFirmwareRevisionCharUuid = 0x2A26;
constexpr uint16_t kModelNumberCharUuid = 0x2A24;

// What this build reports as its firmware revision. TRAILINK_VERSION is set per
// environment in platformio.ini (scripts/git_branch.py adds branch and short SHA
// for env:default), so it names the build rather than the product.
#ifndef TRAILINK_VERSION
#define TRAILINK_VERSION "unknown"
#endif

// The advertised BLE name for the board this binary is running on right now.
// BoardConfig::ACTIVE is set once at boot (HalGPIO::begin(), from runtime
// fingerprinting for the shared X4/X3 binary, or fixed at compile time for a
// board with its own build like the LilyGo T5S3) -- see BoardConfig.h,
// "Runtime-active profile". Every name here is wire-visible, matched by
// BleLink.kt's KNOWN_DEVICE_NAMES (parent xteink repo, android/), so adding a
// board here means adding its name there in the same change.
//
// A `default:` case, not an exhaustive switch, on purpose: this file builds
// against two different `BoardConfig::Board` enums with different members --
// the real one (freeink-sdk/libs/hardware/BoardConfig/include/BoardConfig.h)
// on device, and the simulator's own reduced one
// (explorink-simulator/src/BoardConfig.h, see this project's platformio.ini,
// "BoardConfig and XteinkDetect are deliberately absent") in the simulator
// build. Only the five map-relevant boards below are named identically in
// both; everything else (M5Stack/Murphy/DeLink/PaperMono/...) exists in one
// header and not the other, so listing it out would fail to compile in
// whichever build doesn't have it.
// The two names the active board answers to, resolved in one switch so a board
// added here cannot get one of them and silently keep the fallback for the
// other.
//
// **A third table of board names already exists**, DeviceIdentity::name()
// (lib/DeviceIdentity/DeviceIdentity.cpp), which answers `X4Pro` / `T5S3Pro`
// for the OTA release list -- and its own comment asks the next person to keep
// it in step with this function. Three strings per board across two files with
// no shared source is a merge waiting to be done; it is not done here because
// DeviceIdentity's strings are wire-visible to the release server and changing
// them is its own change with its own hardware pass. Adding a board means
// editing both files.
struct BoardNames {
  // Wire-visible, matched by BleLink.kt's KNOWN_DEVICE_NAMES and shown in the
  // CompanionDeviceManager dialog. Must not change casually.
  const char* bleName;
  // DIS Model Number String (0x2A24). Read by a human or logged by the app,
  // never matched on, so it is spelled for reading rather than for parsing.
  const char* modelName;
};

BoardNames boardNamesForActiveBoard() {
  using BoardConfig::Board;
  switch (BoardConfig::ACTIVE.board) {
    case Board::XteinkX4:
      return {"XteinkX4Map", "Xteink X4"};
    // Same DeviceType::X3 as far as the phone or the rider needs to know --
    // Uc8279 is a newer X3 production run's panel controller
    // (BoardConfig.h:307), not a different device. That holds for the model
    // number too: a production run is not a model.
    case Board::XteinkX3:
    case Board::XteinkX3Uc8279:
      return {"XteinkX3Map", "Xteink X3"};
    case Board::XteinkX4Pro:
      return {"XteinkX4ProMap", "Xteink X4 Pro"};
#if FREEINK_DEVICE_X4CLASSIC  // the simulator's BoardConfig has no such enumerator
    case Board::XteinkX4Classic:
      return {"XteinkX4CMap", "Xteink X4 Classic"};
#endif
    case Board::LilyGoT5S3:
      return {"LilyGoT5S3Map", "LilyGo T5 S3 Pro"};
    default:
      // Not an ExplorInk map target today -- falls through to the generic
      // name below rather than adding one nobody uses.
      return {kBleDeviceNameFallback, "ExplorInk"};
  }
}

const char* bleDeviceNameForActiveBoard() { return boardNamesForActiveBoard().bleName; }

portMUX_TYPE g_mux = portMUX_INITIALIZER_UNLOCKED;

NimBLEServer* g_server = nullptr;
NimBLECharacteristic* g_positionChar = nullptr;
NimBLECharacteristic* g_commandChar = nullptr;
NimBLECharacteristic* g_transferChar = nullptr;
NimBLECharacteristic* g_transferStatusChar = nullptr;
NimBLECharacteristic* g_clientInfoChar = nullptr;

// Signaled from CommandCharCallbacks::onStatus when the peer actually
// confirms an indication -- see sendCommandReply for why this matters more
// than indicate()'s own return value.
SemaphoreHandle_t g_indicateAckSem = nullptr;

BlePositionServer& self() { return BlePositionServer::getInstance(); }

class PositionCharCallbacks : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* characteristic, NimBLEConnInfo&) override {
    const NimBLEAttValue value = characteristic->getValue();
    self().onWriteIngest(value.data(), value.size());
  }
};

class CommandCharCallbacks : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* characteristic, NimBLEConnInfo&) override {
    const NimBLEAttValue value = characteristic->getValue();
    self().onCommandIngest(value.data(), value.size());
  }

  // Fires once per indicate() call when the peer's ATT-level confirm
  // arrives (or the indication times out) -- `code` is BLE_HS_EDONE on
  // success. Either way the one-indication-in-flight slot is free again.
  void onStatus(NimBLECharacteristic*, NimBLEConnInfo&, int) override {
    if (g_indicateAckSem) xSemaphoreGive(g_indicateAckSem);
  }

  // Whether anybody is listening at all. Same reason the status channel tracks
  // it (below): NimBLE-Arduino has no getSubscribedCount(), and indicate()
  // succeeds into an empty room, so this is the only way a screen can tell a
  // connected phone from no phone.
  void onSubscribe(NimBLECharacteristic*, NimBLEConnInfo&, uint16_t subValue) override {
    // bit1 is indications, bit0 notifications. **Either one counts.**
    //
    // This characteristic offers both (see createCharacteristic below), and a
    // central picks. BlueZ picks notify, so every Linux host does; the Android
    // app happens to pick indicate. Counting only indications therefore meant a
    // whole class of perfectly working clients was invisible: replies reached
    // them (onStatus fires for a notification too, so sendCommandReply's
    // confirm wait returns normally), but isCommandSubscribed() answered false,
    // and every unsolicited ask -- NEED_TILES from the sync screen and from the
    // map's autosync -- was silently withheld.
    //
    // Measured on hardware 2026-08-07: a bleak client subscribed, read the
    // viewport with `tiles` and got all four reply lines, while the device
    // logged "command channel unsubscribed" and never asked for anything.
    self().onCommandSubscribe((subValue & 0x0003) != 0);
  }
};

// The file transfer data channel. No onStatus here on purpose: this
// characteristic never indicates, so it must not touch the command channel's
// one-in-flight semaphore.
//
// This callback runs synchronously inside NimBLE's GATT access handler and the
// ATT write response is sent only once it returns (NimBLEServer.cpp,
// BLE_GATT_ACCESS_OP_WRITE_CHR -> writeEvent). That is what makes the write
// response mean "the bytes are on the card", so a slow SD write here is the
// flow control working, not a stall.
//
// getValue() returns by value, so every chunk costs one malloc/memcpy/free of
// the payload. Known and accepted: the copy is freed before the next one is
// made, so it reuses the same block rather than fragmenting the heap, and it
// is microseconds against a millisecond SD write. NimBLE's protected
// getAttVal() is the no-copy version and is not reachable from here.
class TransferCharCallbacks : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* characteristic, NimBLEConnInfo&) override {
    const NimBLEAttValue value = characteristic->getValue();
    self().onTransferIngest(value.data(), value.size());
  }
};

// The file transfer status channel. Only job is remembering whether anybody
// is listening -- there is no getSubscribedCount() in NimBLE-Arduino, and a
// transfer must not start with its verdict going nowhere.
class TransferStatusCharCallbacks : public NimBLECharacteristicCallbacks {
  void onSubscribe(NimBLECharacteristic*, NimBLEConnInfo&, uint16_t subValue) override {
    // bit1 is indications, bit0 notifications. Only indications count here,
    // and unlike the command channel that is not a choice: this characteristic
    // is created INDICATE-only, so notify is not a subscription a central can
    // even make.
    self().onTransferSubscribe((subValue & 0x0002) != 0);
  }
};

// The client half of the version handshake. One short write, no reply, no
// parsing -- the bytes are sanitised and stored, and that is the whole
// contract. Same shape as PositionCharCallbacks above and for the same reason:
// this runs on the NimBLE host task, where the less that happens the better.
class ClientInfoCharCallbacks : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* characteristic, NimBLEConnInfo&) override {
    const NimBLEAttValue value = characteristic->getValue();
    self().onClientInfoIngest(value.data(), value.size());
  }
};

class ServerCallbacks : public NimBLEServerCallbacks {
  // What the link actually negotiated. Every throughput number for the transfer
  // channel depends on these two and neither is knowable from a return value --
  // the central drives both (docs/optimization/03-ble-link.md, step 1).
  void onConnect(NimBLEServer*, NimBLEConnInfo& info) override {
    self().onConnIntervalChanged(info.getConnInterval());
    self().onConnHandleChanged(info.getConnHandle());
    // A central got in, so advertising was up whatever the last start() said.
    // NimBLE stops advertising for the duration of the connection by design,
    // and that is not a failure to retry.
    self().onAdvertisingState(true);
    // A connect is "advertising just mattered again" same as a disconnect --
    // reset the fast-phase window so a phone that connects right at the edge
    // of the slow phase and then drops a few seconds later gets a full fresh
    // 30 s of fast advertising, not whatever was left of the window it
    // interrupted (BlePositionServer.h, "Two-phase advertising interval").
    self().resetAdvertisingPhase();
    // Interval is in 1.25 ms units.
    LOG_INF("BLEPOS", "connected: interval %u units (%u ms), latency %u, timeout %u",
            static_cast<unsigned>(info.getConnInterval()), static_cast<unsigned>(info.getConnInterval() * 5 / 4),
            static_cast<unsigned>(info.getConnLatency()), static_cast<unsigned>(info.getConnTimeout()));
  }

  // The central can change the interval mid-connection, and it does: the phone
  // app asks for a fast one while a tile sync runs and gives it back afterwards
  // (android/README.md). Without this hook the log only ever showed the interval
  // agreed at connect, so there was no way to tell whether that request landed --
  // and the interval, not the MTU, is what caps the transfer.
  void onConnParamsUpdate(NimBLEConnInfo& info) override {
    self().onConnIntervalChanged(info.getConnInterval());
    LOG_INF("BLEPOS", "conn params: interval %u units (%u ms), latency %u, timeout %u",
            static_cast<unsigned>(info.getConnInterval()), static_cast<unsigned>(info.getConnInterval() * 5 / 4),
            static_cast<unsigned>(info.getConnLatency()), static_cast<unsigned>(info.getConnTimeout()));
  }

  void onMTUChange(uint16_t mtu, NimBLEConnInfo&) override {
    self().onMtuChanged(mtu);
    // The second number is the one that matters: 3 bytes of ATT header plus the
    // 5-byte chunk header come off every write, so a 23-byte MTU carries 15
    // bytes of file per transaction and a 256-byte one carries 248. Above MTU
    // 515 the 512-byte attribute cap binds instead -- see bleMaxChunkPayload().
    LOG_INF("BLEPOS", "MTU now %u, file payload %u bytes per chunk", static_cast<unsigned>(mtu),
            static_cast<unsigned>(bleMaxChunkPayload(mtu)));
  }

  // NimBLE-Arduino stops advertising once a central connects and does not
  // resume automatically -- restart it on disconnect so a dropped link
  // (out of range, phone Bluetooth toggled) can reconnect without a reboot.
  //
  // start() can fail (e.g. transient "host not synced" right after a link
  // drop) and an unchecked call is how BLE goes silently, permanently deaf --
  // a mid-ride incident showed exactly that while the rest of the device
  // stayed responsive (docs/power-management.md, "BLE stopped accepting
  // connections mid-ride").
  //
  // **One attempt, no retry loop, nothing blocking.** This method runs on the
  // NimBLE host task, and the sync event that clears the most likely failure
  // cause ("host not synced", NimBLEAdvertising.cpp:189-192) is dispatched on
  // that same task. The 5x50 ms vTaskDelay loop this replaces therefore
  // blocked the very event it was waiting for -- all five attempts failed by
  // construction and nothing retried afterwards, so the radio stayed dead
  // until the rider left the screen and came back
  // (docs/ble-review-2026-08.md item 3). A failure is handed to the activity
  // task instead, via BlePositionServer::serviceAdvertising().
  void onDisconnect(NimBLEServer*, NimBLEConnInfo&, int) override {
    // Before advertising again: a file transfer in flight is dead the moment
    // the link drops. Resuming across a reconnect is deliberately not built
    // (docs/ble-map-transfer-brief.md, non-goals), so the half-written file
    // has to go now rather than sit on the card looking complete.
    self().onCentralDisconnect();
    self().onTransferSubscribe(false);

    // Reconnect UX stays snappy: back to the fast interval whether or not
    // the slow phase had already kicked in before this disconnect.
    // NimBLEAdvertising's m_advParams is set once when the advertising
    // object is created and only ever touched again by
    // maybeEnterSlowAdvertising() and here -- there is no "restore defaults"
    // call, so a link that dropped while slow needs 0/0 set explicitly
    // rather than assumed. 0 on both bounds is what makes the host
    // substitute BLE_GAP_ADV_FAST_INTERVAL1 (ble_gap.c:3401,
    // docs/ble-advertising.md).
    NimBLEAdvertising* advertising = NimBLEDevice::getAdvertising();
    advertising->setMinInterval(0);
    advertising->setMaxInterval(0);
    self().resetAdvertisingPhase();

    self().onAdvertisingState(advertising->start());
  }
};

PositionCharCallbacks g_charCallbacks;
CommandCharCallbacks g_commandCallbacks;
TransferCharCallbacks g_transferCallbacks;
TransferStatusCharCallbacks g_transferStatusCallbacks;
ClientInfoCharCallbacks g_clientInfoCallbacks;
ServerCallbacks g_serverCallbacks;

}  // namespace

bool BlePositionServer::begin(const char* deviceName) {
  LOG_DBG("BLEPOS", "begin: start, begun_=%d, isInitialized=%d", (int)begun_, (int)NimBLEDevice::isInitialized());
  if (begun_) return true;

  // Resolved once and reused for both init() and setName() below -- the two
  // must agree, or the GAP Device Name characteristic and the scan-response
  // name a phone actually filters on would name two different boards.
  // The model number is read off the board whatever the caller passed: an
  // override names what this advertises as, not what hardware it is.
  const BoardNames boardNames = boardNamesForActiveBoard();
  const char* resolvedName = deviceName ? deviceName : boardNames.bleName;

  // The NimBLE host + BT controller are the single biggest heap consumer on the
  // map screen: measured on hardware 2026-08-10, entering the map costs 75 KB of
  // a 124 KB free heap and only 7.7 KB of that is the tile source
  // (docs/map-memory.md). This bracket is what splits the two, so the split is a
  // number instead of a subtraction. Same reasoning as MapActivity's own
  // before/after log around the tile source allocation.
  const uint32_t heapBeforeBegin = esp_get_free_heap_size();

  // Self-heal a partial teardown, same reasoning as BleKeyboardHost::begin().
  if (NimBLEDevice::isInitialized()) {
    LOG_DBG("BLEPOS", "begin: self-heal deinit");
    NimBLEDevice::deinit(true);
    vTaskDelay(pdMS_TO_TICKS(20));
    LOG_DBG("BLEPOS", "begin: self-heal deinit done");
  }

  LOG_DBG("BLEPOS", "begin: calling NimBLEDevice::init");
  if (!NimBLEDevice::init(resolvedName)) {
    LOG_DBG("BLEPOS", "begin: NimBLEDevice::init failed");
    return false;
  }
  LOG_DBG("BLEPOS", "begin: NimBLEDevice::init done");
  // After init, so whatever init does to the host's preferred MTU cannot undo
  // it. setBenchPreferredMtu() has the why.
  // Not in env:simulator: its NimBLE shim (explorink-simulator,
  // src/NimBLEDevice.h) has no setMTU, and its MTU comes from --sim anyway.
#ifndef SIMULATOR
  if (benchPreferredMtu_ != 0) {
    const bool ok = NimBLEDevice::setMTU(benchPreferredMtu_);
    LOG_INF("BLEPOS", "bench: preferred ATT MTU %u %s", static_cast<unsigned>(benchPreferredMtu_),
            ok ? "set" : "REFUSED");
  }
#endif

  // Keyed on the IPC config symbol, not on the chip: the simulator's stub
  // FreeRTOS has neither it nor xTaskGetHandle, and the C3 has it but is
  // single core, with no ipc0 to ask about.
#if defined(CONFIG_ESP_IPC_TASK_STACK_SIZE) && !(defined(CONFIG_FREERTOS_UNICORE) && CONFIG_FREERTOS_UNICORE)
  // The controller allocates its interrupt from ipc0 (btdm_intr_alloc ->
  // esp_intr_alloc -> heap_caps_malloc), and a level-1 interrupt can stack its
  // frame on top of that. At ESP-IDF's generic 1024 B that overflowed on an X4
  // Pro (BUG-039, T-2086: "Stack canary watchpoint triggered (ipc0)"), so the S3
  // envs set CONFIG_ESP_IPC_TASK_STACK_SIZE. The peak is printed here because
  // the margin is the whole fix: a later config change that shrinks it again
  // shows up as a falling number, not as a panic one boot in four.
  if (TaskHandle_t ipc0 = xTaskGetHandle("ipc0")) {
    LOG_INF("BLEPOS", "ipc0 stack: %u of %u B never used after controller init",
            static_cast<unsigned>(uxTaskGetStackHighWaterMark(ipc0)),
            static_cast<unsigned>(CONFIG_ESP_IPC_TASK_STACK_SIZE));
  }
#endif

  if (!g_indicateAckSem) {
    g_indicateAckSem = xSemaphoreCreateBinary();
  }

  // No pairing/bonding. Written when this was a short-range, low-stakes,
  // write-only position channel, and still right for that channel. It stopped
  // being the whole story when wallet documents started crossing it (T-2095):
  // link security here would protect them, but BLE pairing covers BLE only and
  // binds to the phone rather than the app, so the documents get their own
  // encrypted channel above GATT instead (docs/sync-channel.md, T-2098). Do not
  // read this line as "the link carries nothing worth protecting".
  NimBLEDevice::setSecurityAuth(/*bonding=*/false, /*mitm=*/false, /*sc=*/false);

  g_server = NimBLEDevice::createServer();
  if (!g_server) {
    NimBLEDevice::deinit(true);
    return false;
  }
  g_server->setCallbacks(&g_serverCallbacks, /*deleteCallbacks=*/false);

  // NimBLEService::start() is deprecated -- services start implicitly when
  // the server starts (i.e. once advertising begins below).
  NimBLEService* service = g_server->createService(kServiceUuid);
  g_positionChar = service->createCharacteristic(kPositionCharUuid, NIMBLE_PROPERTY::WRITE);
  g_positionChar->setCallbacks(&g_charCallbacks);

  // WRITE carries a command line in, INDICATE carries each reply line out.
  // NOTIFY was tried first and doesn't work for this: a GATT notification is
  // unacknowledged by spec, so a back-to-back burst (info's 17 lines + OK)
  // can queue faster than the connection interval drains it, and the
  // controller is allowed to silently drop the overflow -- notify() still
  // returns true because that return value only means "accepted into the
  // host's send queue", not "the peer got it". Confirmed on real hardware:
  // the host-side retry-on-false loop below saw every single one of 18
  // notify() calls succeed on the first attempt, OK included, while the
  // central still never received it. INDICATE requires the peer to confirm
  // each one before NimBLE will send the next, so the host naturally
  // serializes them and a busy/still-pending indicate() actually returns
  // false for the retry loop to catch. The sender subscribes once and reads
  // replies the same way it would read them off the UART, one line per
  // indication.
  g_commandChar = service->createCharacteristic(
      kCommandCharUuid, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::NOTIFY | NIMBLE_PROPERTY::INDICATE);
  g_commandChar->setCallbacks(&g_commandCallbacks);

  // The transfer pair. WRITE (with response) in, INDICATE out -- see the
  // TransferHooks comment in BlePositionServer.h for why the write response
  // is the only flow control this needs.
  g_transferChar = service->createCharacteristic(kTransferCharUuid, NIMBLE_PROPERTY::WRITE);
  g_transferChar->setCallbacks(&g_transferCallbacks);
  g_transferStatusChar = service->createCharacteristic(kTransferStatusCharUuid, NIMBLE_PROPERTY::INDICATE);
  g_transferStatusChar->setCallbacks(&g_transferStatusCallbacks);

  // Write-only: the device never reads this back out to anyone. A client that
  // wants to know what it told us already knows.
  g_clientInfoChar = service->createCharacteristic(kClientInfoCharUuid, NIMBLE_PROPERTY::WRITE);
  g_clientInfoChar->setCallbacks(&g_clientInfoCallbacks);

  // The standard half of the version handshake -- see kDeviceInfoServiceUuid.
  // A second service on the same server; g_server->start() below starts both.
  // Values are set once here and never change for the life of this link: the
  // firmware cannot update itself while running, and the board it is running on
  // cannot change either.
  //
  // Not stored in a global: nothing writes to these after construction, so
  // there is no later caller to keep a handle for.
  NimBLEService* deviceInfo = g_server->createService(NimBLEUUID(kDeviceInfoServiceUuid));
  if (deviceInfo) {
    NimBLECharacteristic* firmwareRevision =
        deviceInfo->createCharacteristic(NimBLEUUID(kFirmwareRevisionCharUuid), NIMBLE_PROPERTY::READ);
    if (firmwareRevision) firmwareRevision->setValue(TRAILINK_VERSION);
    NimBLECharacteristic* modelNumber =
        deviceInfo->createCharacteristic(NimBLEUUID(kModelNumberCharUuid), NIMBLE_PROPERTY::READ);
    if (modelNumber) modelNumber->setValue(boardNames.modelName);
  } else {
    // Not fatal, deliberately. Losing the map service is losing the feature;
    // losing this one costs a version string in a bug report, and a rider
    // whose device still works is worth more than a clean failure here.
    LOG_ERR("BLEPOS", "device information service failed to create");
  }

  // Explicit, though NimBLEAdvertising::start() would call it: the GATT table
  // is built here, and building it before advertising is announced is the
  // difference between a central seeing both characteristics and seeing
  // whatever the previous session registered.
  if (!g_server->start()) {
    LOG_ERR("BLEPOS", "GATT server failed to start");
    NimBLEDevice::deinit(true);
    return false;
  }

  NimBLEAdvertising* advertising = NimBLEDevice::getAdvertising();
  advertising->addServiceUUID(kServiceUuid);
  // The name goes in the scan response, not the advertisement, and it has to be
  // set here rather than relying on init(): NimBLEDevice::init()'s name only
  // reaches the GAP Device Name characteristic (readable after connecting), and
  // NimBLE 2.x defaults scan response off (NimBLEAdvertising.cpp:44). So before
  // this the device advertised flags plus one service UUID and no name at all --
  // and the phone's name filter (BleLink.kt, ScanFilter.setDeviceName) could
  // never match. Scan response rather than the advertisement because the payload
  // is full: flags (3 B) plus a 128-bit service UUID (18 B) is 21 of 31 bytes and
  // the name needs 13 more. An active scan reads the scan response, which is what
  // Android does. Why it matters: the phone app wakes itself when this screen
  // opens, and the CompanionDeviceManager association dialog names the device to
  // the rider off this string (../../docs/ble-app-wake.md in the parent repo).
  advertising->enableScanResponse(true);
  advertising->setName(resolvedName);
  if (!advertising->start()) {
    LOG_ERR("BLEPOS", "advertising failed to start");
    NimBLEDevice::deinit(true);
    return false;
  }

  portENTER_CRITICAL(&g_mux);
  hasUpdate_ = false;
  latest_ = PositionUpdate{};
  commandHead_ = 0;
  commandTail_ = 0;
  // A status line parked by the last session belongs to a transfer whose peer
  // is long gone. Same reasoning as the command ring above.
  pendingStatusHead_ = 0;
  pendingStatusTail_ = 0;
  ++pendingStatusGen_;
  // Redundant against end(), which clears it too, and kept anyway: every other
  // cross-task field here is cleared on both sides of the bracket, and the one
  // that is not is the one a later rewrite of end() silently leaves stale.
  clientVersion_[0] = '\0';
  portEXIT_CRITICAL(&g_mux);
  transferSubscribed_ = false;
  commandSubscribed_ = false;
  // Advertising is up as of the start() above, so no retry is owed. Cleared
  // here rather than trusted from the last session: end() and begin() can be
  // seconds apart across a screen exit and re-entry.
  advertisingDown_ = false;
  lastAdvertisingAttemptMs_ = 0;
  // The advertising object was just (re)created above with default (fast)
  // interval bounds -- start the fast-phase clock fresh so a map screen just
  // opened gets the snappy interval, not whatever was left of a previous
  // session's window.
  resetAdvertisingPhase();

  begun_ = true;
  const uint32_t heapAfterBegin = esp_get_free_heap_size();
  LOG_INF("BLEPOS", "heap: %lu before begin, %lu after, delta %ld", (unsigned long)heapBeforeBegin,
          (unsigned long)heapAfterBegin, (long)heapBeforeBegin - (long)heapAfterBegin);
  return true;
}

void BlePositionServer::end() {
  if (!begun_) return;
  begun_ = false;

  // The other half of begin()'s bracket. The deinit below claims to return the
  // host + controller RAM; this is what checks that it does.
  const uint32_t heapBeforeEnd = esp_get_free_heap_size();

  NimBLEDevice::getAdvertising()->stop();
  g_positionChar = nullptr;
  g_commandChar = nullptr;
  g_transferChar = nullptr;
  g_transferStatusChar = nullptr;
  g_clientInfoChar = nullptr;
  // The device information service's two characteristics have no global: they
  // are written once in begin() and never touched again, so there is no
  // pointer here to stale. deinit() below frees them with the rest.
  g_server = nullptr;  // owned by the NimBLE stack; freed by deinit() below

  // Nothing can call a hook once the stack is down, and leaving a pointer to
  // an activity that is about to be deleted registered is how a callback
  // outlives its owner.
  //
  // Every owner detaches first (MapTransferReceiver::detach, WalletSyncLink::
  // stop), so hooks still set here mean either an owner did not, or something
  // that is not an owner stopped the radio under one (CMD:BLE OFF on the map
  // screen, a bench command, main.cpp). That is not harmless: the
  // owner's receiver still believes it is attached, and if the same screen
  // calls begin() again it receives nothing while saying it can. T-2111 was
  // exactly that, silent, on the map screen's Observe round trip. The clear
  // below stays as the safety net; the log is what makes the miss visible.
  portENTER_CRITICAL(&g_mux);
  const bool hooksLeftSet = transferHooks_.onFrame != nullptr || transferHooks_.onDisconnect != nullptr;
  transferHooks_ = TransferHooks{};
  portEXIT_CRITICAL(&g_mux);
  if (hooksLeftSet) {
    LOG_ERR("BLEPOS", "end: transfer hooks still set, receiver was not detached first");
  }
  transferSubscribed_ = false;
  commandSubscribed_ = false;
  // Nothing is advertising once the stack is down, so there is nothing to be
  // down about. Left set, the flag would be the first thing a re-entered
  // screen acted on -- against a stack that had not been built yet.
  advertisingDown_ = false;

  // Return the NimBLE host + BT controller RAM to the heap. Retry once if
  // the stack didn't fully tear down, same pattern as BleKeyboardHost::end().
  NimBLEDevice::deinit(true);
  if (NimBLEDevice::isInitialized()) {
    vTaskDelay(pdMS_TO_TICKS(50));
    NimBLEDevice::deinit(true);
  }

  portENTER_CRITICAL(&g_mux);
  hasUpdate_ = false;
  commandHead_ = 0;
  commandTail_ = 0;
  pendingStatusHead_ = 0;
  pendingStatusTail_ = 0;
  ++pendingStatusGen_;
  // Not covered by onCentralDisconnect: the radio can be stopped with a phone
  // still connected -- entering Observe mode does exactly that
  // (docs/ble-advertising.md) -- and NimBLE fires no disconnect callback for a
  // link torn down from this side. Left set, the next screen to raise the radio
  // would start out believing a client had already introduced itself.
  clientVersion_[0] = '\0';
  portEXIT_CRITICAL(&g_mux);

  const uint32_t heapAfterEnd = esp_get_free_heap_size();
  LOG_INF("BLEPOS", "heap: %lu before end, %lu after, returned %ld", (unsigned long)heapBeforeEnd,
          (unsigned long)heapAfterEnd, (long)heapAfterEnd - (long)heapBeforeEnd);
}

bool BlePositionServer::getLatest(PositionUpdate& out) const {
  bool got = false;
  portENTER_CRITICAL(&g_mux);
  if (hasUpdate_) {
    out = latest_;
    got = true;
  }
  portEXIT_CRITICAL(&g_mux);
  return got;
}

void BlePositionServer::onWriteIngest(const uint8_t* data, size_t len) {
  // Fixed 21-byte payload (see BlePositionServer.h) -- ignore anything else
  // rather than guess at a partial/malformed write. A 12-byte or 19-byte
  // packet from an older format lands here and is dropped, deliberately.
  if (!data || len != kPositionPacketBytes) return;

  // memcpy for every multi-byte field: `data` is a NimBLE attribute buffer
  // with no alignment guarantee, and the ESP32-C3 faults on an unaligned
  // wide load (firmware CLAUDE.md, "RISC-V Alignment").
  PositionUpdate update;
  memcpy(&update.lat, data + 0, sizeof(update.lat));
  memcpy(&update.lon, data + 4, sizeof(update.lon));
  memcpy(&update.utc, data + 8, sizeof(update.utc));
  memcpy(&update.tzOffsetMin, data + 12, sizeof(update.tzOffsetMin));
  update.heading = data[14];
  update.seq = data[15];
  update.flags = data[16];
  update.accuracyM = data[17];
  update.speedKmh = data[18];
  memcpy(&update.altitudeM, data + 19, sizeof(update.altitudeM));
  update.hasAltitude = (update.flags & 0x02) != 0;

  // Outside the critical section: millis() is a read of the FreeRTOS tick and
  // has no business inside one.
  const uint32_t stamp = millis();

  portENTER_CRITICAL(&g_mux);
  latest_ = update;
  hasUpdate_ = true;
  // utc == 0 means the sender has no clock (see the wire format above), so it
  // must not overwrite a good anchor with "no time".
  if (update.utc != 0) {
    clockUtc_ = update.utc;
    clockStampMs_ = stamp;
    clockTzOffsetMin_ = update.tzOffsetMin;
  }
  portEXIT_CRITICAL(&g_mux);
}

bool BlePositionServer::localTimeNow(uint32_t& localUnixSeconds) const {
  portENTER_CRITICAL(&g_mux);
  const uint32_t anchorUtc = clockUtc_;
  const uint32_t anchorMs = clockStampMs_;
  const int16_t tzOffsetMin = clockTzOffsetMin_;
  portEXIT_CRITICAL(&g_mux);

  if (anchorUtc == 0) return false;

  // Unsigned wrap-around subtraction: correct across the millis() rollover.
  const uint32_t elapsedSec = (millis() - anchorMs) / 1000;
  localUnixSeconds = anchorUtc + elapsedSec + static_cast<int32_t>(tzOffsetMin) * 60;
  return true;
}

bool BlePositionServer::utcNow(uint32_t& unixSeconds) const {
  portENTER_CRITICAL(&g_mux);
  const uint32_t anchorUtc = clockUtc_;
  const uint32_t anchorMs = clockStampMs_;
  portEXIT_CRITICAL(&g_mux);

  if (anchorUtc == 0) return false;

  const uint32_t elapsedSec = (millis() - anchorMs) / 1000;
  unixSeconds = anchorUtc + elapsedSec;
  return true;
}

void BlePositionServer::onCommandIngest(const uint8_t* data, size_t len) {
  if (!data || len == 0) return;

  portENTER_CRITICAL(&g_mux);
  const size_t head = commandHead_;
  const size_t tail = commandTail_;
  // One slot is always left empty so head == tail can only ever mean empty.
  const size_t free = (tail + kCommandRingBytes - head - 1) % kCommandRingBytes;
  if (len <= free) {
    for (size_t i = 0; i < len; ++i) {
      commandRing_[(head + i) % kCommandRingBytes] = static_cast<char>(data[i]);
    }
    commandHead_ = (head + len) % kCommandRingBytes;
  }
  // Else: dropped whole. Writing the part that fits would leave a truncated
  // command in the ring, and a truncated command can still parse.
  portEXIT_CRITICAL(&g_mux);
}

size_t BlePositionServer::readCommandBytes(char* out, size_t max) {
  if (!out || max == 0) return 0;

  size_t count = 0;
  portENTER_CRITICAL(&g_mux);
  size_t tail = commandTail_;
  const size_t head = commandHead_;
  while (count < max && tail != head) {
    out[count++] = commandRing_[tail];
    tail = (tail + 1) % kCommandRingBytes;
  }
  commandTail_ = tail;
  portEXIT_CRITICAL(&g_mux);
  return count;
}

void BlePositionServer::onClientInfoIngest(const uint8_t* data, size_t len) {
  if (!data || len == 0) return;

  // Sanitised into a local first, so the critical section below is a memcpy and
  // nothing else -- this runs on the NimBLE host task.
  //
  // The bytes come from whoever is in radio range, with no pairing and no
  // ownership check (CLAUDE.md, "Security"), and their destination is a log
  // line -- which reaches the SD crash report through getLastLogs()
  // (lib/hal/HalSystem.cpp). Two classes are filtered, both because of where
  // the string ends up rather than because of what it means:
  //
  //   - Anything outside printable ASCII. A control character garbles a
  //     terminal or a log file for everything that follows it.
  //   - `,` `"` `%` `\`. Exactly what scripts/git_branch.py strips from
  //     TRAILINK_VERSION, and for the same stated reason: a value that lands in
  //     a CSV column or a printf format string must not be able to break
  //     either. This string shares that fate, so it shares the rule.
  //
  // '?' rather than a drop so a mangled string still shows its own length.
  char clean[kClientVersionBytes];
  const size_t copied = len < sizeof(clean) - 1 ? len : sizeof(clean) - 1;
  for (size_t i = 0; i < copied; ++i) {
    const char c = static_cast<char>(data[i]);
    const bool printable = c >= 0x20 && c <= 0x7E;
    const bool hostile = c == ',' || c == '"' || c == '%' || c == '\\';
    clean[i] = (printable && !hostile) ? c : '?';
  }
  clean[copied] = '\0';

  portENTER_CRITICAL(&g_mux);
  std::memcpy(clientVersion_, clean, copied + 1);
  portEXIT_CRITICAL(&g_mux);

  // INF rather than DBG: this is the one line that says which app build a
  // session ran against, and a release env logs nothing below INF.
  LOG_INF("BLEPOS", "client: %s", clean);
}

bool BlePositionServer::clientVersion(char* out, size_t max) const {
  if (!out || max == 0) return false;

  portENTER_CRITICAL(&g_mux);
  // Bounded by the destination, not by the source: a caller with a short
  // buffer gets a truncated string rather than a smashed stack.
  size_t i = 0;
  while (i + 1 < max && clientVersion_[i] != '\0') {
    out[i] = clientVersion_[i];
    ++i;
  }
  out[i] = '\0';
  // The answer is about the stored string, not about how much of it fitted.
  // `i != 0` would read as "did not say" to a caller whose buffer is one byte
  // long, with a version sitting right there.
  const bool have = clientVersion_[0] != '\0';
  portEXIT_CRITICAL(&g_mux);

  return have;
}

bool BlePositionServer::sendCommandReply(const char* line) {
  if (line == nullptr) return false;

  // Newline included so a receiver that concatenates indications gets the same
  // stream the UART produces.
  char buf[128];
  const int written = snprintf(buf, sizeof(buf), "%s\n", line);
  if (written <= 0) return false;
  const size_t length = static_cast<size_t>(written) < sizeof(buf) ? static_cast<size_t>(written) : sizeof(buf) - 1;
  return sendCommandBlock(buf, length);
}

bool BlePositionServer::sendCommandBlock(const char* text, size_t len) {
  if (!begun_ || g_commandChar == nullptr || text == nullptr || len == 0) return false;

  // Chunk to whatever fits in one indication on this link. Measured on
  // hardware 2026-08-14/15: this used to hand the whole block to indicate()
  // in one call, and anything past commandPayloadBytes() was silently
  // truncated on the wire -- no error, indicate() still returned true, the
  // caller believed it was delivered. `NEED_TILES 102 fmt 3\n` (21 bytes)
  // against a pre-MTU-exchange link (20-byte payload floor) lost exactly its
  // trailing '\n'; the phone's line reassembler (BleLink.kt) then held the
  // line forever waiting for a terminator that never came, and the ask never
  // registered as received. Splitting mid-line is safe: the receiver
  // reassembles a byte stream and only splits on '\n' itself (BleLink.kt),
  // so a line arriving as several indications reads identically to one.
  //
  // commandPayloadBytes() floors at 20, so chunkLen below is never zero and
  // this loop always makes progress. Pointer arithmetic over the caller's
  // own buffer -- no allocation.
  const uint16_t payloadBytes = commandPayloadBytes();
  size_t sent = 0;
  while (sent < len) {
    const size_t remaining = len - sent;
    const size_t chunkLen =
        remaining < static_cast<size_t>(payloadBytes) ? remaining : static_cast<size_t>(payloadBytes);
    if (!sendCommandChunk(text + sent, chunkLen)) {
      // A chunk that fails aborts the whole block -- a half-delivered reply
      // is a distinct, confusing failure (a partial line, or a listing that
      // stops mid-row) and the log says exactly how far it got so the next
      // read of this log is not left guessing.
      LOG_ERR("BLEPOS", "command block send aborted: %u of %u bytes delivered", static_cast<unsigned>(sent),
              static_cast<unsigned>(len));
      return false;
    }
    sent += chunkLen;
  }
  return true;
}

// One indication, one confirm wait. sendCommandBlock() above calls this once
// per chunk; every per-indication behaviour described below applies to each
// chunk individually -- each gets its own retry budget and its own confirm.
bool BlePositionServer::sendCommandChunk(const char* text, size_t len) {
  // Confirmed on real hardware: indicate() returning true only means this
  // indication was accepted into NimBLE's single-slot pending queue, not
  // that the peer received it -- a burst of 18 back-to-back indicate()
  // calls (info's 17 lines + OK) all returned true within about 3ms, yet
  // the phone-equivalent client only ever saw the first and the last one.
  // Each new call overwrites whatever the previous one queued before it
  // could even be sent. The actual per-indication confirm comes later, out
  // of band, via CommandCharCallbacks::onStatus -- so wait for that
  // signal before returning, which serializes replies at the pace the
  // link can really deliver them instead of the pace we can call indicate().
  //
  // **A confirm that does not arrive is a failure, not a pause.** The wait used
  // to be 500 ms and returned `true` either way, which put the clobbering
  // straight back: the next line overwrote a slot the peer had not drained.
  // Measured 2026-08-13 against the Android app -- a five-line `have` reply
  // took 3.9 s (six waits timing out at 500 ms each) and the phone received
  // one of the four tile lines. It then reported "0 stale of 1" for a viewport
  // holding two tiles that were out of date, and the freshness check had been
  // silently answering about a fraction of the screen ever since.
  constexpr int kMaxAttempts = 40;
  constexpr uint32_t kRetryDelayMs = 25;
  // Long enough for a phone that is also servicing position writes and a tile
  // transfer on the same link. The old 500 ms was under what this Android
  // build actually takes.
  constexpr uint32_t kConfirmTimeoutMs = 3000;
  // Above this, say so: the number is a link property nothing else reports,
  // and the batching below is sized against it.
  constexpr uint32_t kSlowConfirmMs = 300;

  for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
    // Drain any stale give() (e.g. a previous reply's confirm landing after
    // its own wait already timed out) so this wait can't return instantly
    // on a signal that isn't for this indication.
    xSemaphoreTake(g_indicateAckSem, 0);
    // indicate(data, len) copies into NimBLE's own indication buffer; the
    // no-arg indicate() sends m_value, which this characteristic is also
    // peer-writable into, so a command crossing the reply between
    // setValue() and indicate() would replace it (review doc
    // docs/ble-review-2026-08.md item 6).
    if (g_commandChar->indicate(reinterpret_cast<const uint8_t*>(text), len)) {
      const uint32_t startedMs = millis();
      if (xSemaphoreTake(g_indicateAckSem, pdMS_TO_TICKS(kConfirmTimeoutMs)) != pdTRUE) {
        // Not retried: the peer may still be about to take this one, and
        // sending it again would put a duplicate line into a listing whose
        // whole point is a count that adds up.
        LOG_ERR("BLEPOS", "reply unconfirmed after %lu ms, %u bytes dropped",
                static_cast<unsigned long>(kConfirmTimeoutMs), static_cast<unsigned>(len));
        // A peer that let a confirm expire is exactly the peer that will not
        // hear a later FETCH_CANCEL either -- callers on their way out check
        // this and skip that doomed send (docs/ble-review-2026-08.md,
        // "Console flush can freeze the activity task").
        lastConfirmTimedOut_ = true;
        return false;
      }
      const uint32_t waitedMs = millis() - startedMs;
      if (waitedMs >= kSlowConfirmMs) {
        LOG_DBG("BLEPOS", "reply confirm took %lu ms for %u bytes", static_cast<unsigned long>(waitedMs),
                static_cast<unsigned>(len));
      }
      // A confirm did arrive, so whatever the last attempt was, the peer is
      // hearing us again -- clear the flag so a stale timeout from an earlier
      // reply does not keep suppressing FETCH_CANCEL forever.
      lastConfirmTimedOut_ = false;
      return true;
    }
    vTaskDelay(pdMS_TO_TICKS(kRetryDelayMs));
  }
  LOG_ERR("BLEPOS", "reply indicate failed after %d attempts: %.*s", kMaxAttempts, static_cast<int>(len), text);
  return false;
}

void BlePositionServer::setTransferHooks(const TransferHooks& hooks) {
  portENTER_CRITICAL(&g_mux);
  transferHooks_ = hooks;
  portEXIT_CRITICAL(&g_mux);
}

void BlePositionServer::onTransferSubscribe(bool subscribed) {
  transferSubscribed_ = subscribed;
  LOG_DBG("BLEPOS", "transfer status %s", subscribed ? "subscribed" : "unsubscribed");
}

void BlePositionServer::onMtuChanged(uint16_t mtu) { mtu_ = mtu; }

void BlePositionServer::onConnIntervalChanged(uint16_t units) { connIntervalUnits_ = units; }

void BlePositionServer::onConnHandleChanged(uint16_t connHandle) { connHandle_ = connHandle; }

// Read fresh, not cached: the last connection's RSSI is not a fact about the
// current one, and this is a single HCI round trip, not a channel worth
// polling and storing every frame.
int8_t BlePositionServer::rssi() const {
  if (connHandle_ == BLE_HS_CONN_HANDLE_NONE) return 0;
  int8_t value = 0;
  return ble_gap_conn_rssi(connHandle_, &value) == 0 ? value : 0;
}

void BlePositionServer::onCommandSubscribe(bool subscribed) {
  commandSubscribed_ = subscribed;
  LOG_DBG("BLEPOS", "command channel %s", subscribed ? "subscribed" : "unsubscribed");
}

void BlePositionServer::onTransferIngest(const uint8_t* data, size_t len) {
  if (!data || len == 0) return;

  // Copied out under the lock, called outside it: the hook writes to the SD
  // card, which takes a mutex, and taking a mutex inside a critical section
  // is a crash.
  portENTER_CRITICAL(&g_mux);
  const TransferHooks hooks = transferHooks_;
  portEXIT_CRITICAL(&g_mux);

  if (hooks.onFrame) {
    hooks.onFrame(hooks.ctx, data, len);
  } else {
    // The begin-before-attach window: the phone's write beat
    // MapTransferReceiver::attach() to the mutex, or the activity is
    // between screens. Self-healing (the phone retries, or the next
    // attach() covers the next frame) -- LOG_DBG, not LOG_ERR, but silent
    // drops with no line at all are exactly the kind of gap that stops
    // looking self-healing when a frame keeps missing anyway.
    LOG_DBG("BLEPOS", "transfer frame dropped, no hook attached (%u bytes)", static_cast<unsigned>(len));
  }
}

void BlePositionServer::onCentralDisconnect() {
  // A subscription belongs to a connection, and NimBLE does not fire
  // onSubscribe(0) when the link simply drops. Left set, a screen waiting for a
  // phone would go on believing one is there long after it walked away.
  commandSubscribed_ = false;
  transferSubscribed_ = false;
  // The MTU belongs to the connection too -- reporting the last link's number
  // while nothing is connected is how a stale figure ends up in a bug report.
  mtu_ = 0;
  connIntervalUnits_ = 0;
  connHandle_ = BLE_HS_CONN_HANDLE_NONE;

  portENTER_CRITICAL(&g_mux);
  const TransferHooks hooks = transferHooks_;
  // A parked status line is addressed to the peer that just left. Held, it
  // would go out on the next link, about a transfer that connection never made.
  pendingStatusHead_ = 0;
  pendingStatusTail_ = 0;
  ++pendingStatusGen_;
  // Same reasoning as the MTU above: the client's version belongs to the
  // connection that stated it. The next phone may be a different build, or an
  // older one that never writes it at all -- and a stale string there would be
  // read as that phone's answer.
  clientVersion_[0] = '\0';
  portEXIT_CRITICAL(&g_mux);

  if (hooks.onDisconnect) hooks.onDisconnect(hooks.ctx);
}

void BlePositionServer::onAdvertisingState(bool up) {
  const bool wasDown = advertisingDown_.exchange(!up);
  if (up) return;

  // Stamped here so serviceAdvertising()'s first retry lands a full
  // kAdvertisingRetryMs after this failed attempt, not on the next loop() tick.
  lastAdvertisingAttemptMs_ = millis();
  // Once per failure, not once per retry. retryAdvertising() logs its own
  // failures at DBG, so a radio that is dead for good costs one line, not one
  // line per second for the rest of the ride.
  if (!wasDown) {
    LOG_ERR("BLEPOS", "advertising restart failed; the activity task will retry every %lu ms",
            static_cast<unsigned long>(kAdvertisingRetryMs));
  }
}

void BlePositionServer::retryAdvertising() {
  if (!begun_ || !advertisingDown_) return;

  const uint32_t now = millis();
  // Unsigned wrap is the intended arithmetic: millis() rolls over after ~49
  // days and the difference stays correct across the roll.
  if (now - lastAdvertisingAttemptMs_ < kAdvertisingRetryMs) return;
  lastAdvertisingAttemptMs_ = now;

  if (!NimBLEDevice::getAdvertising()->start()) {
    LOG_DBG("BLEPOS", "advertising retry failed, trying again in %lu ms",
            static_cast<unsigned long>(kAdvertisingRetryMs));
    return;
  }
  onAdvertisingState(true);
  LOG_INF("BLEPOS", "advertising restarted from the activity task");
}

void BlePositionServer::serviceAdvertising(bool transferActive) {
  if (!begun_) return;
  // A live link means advertising already did its job, and NimBLE stops it
  // while a central is connected by design -- retrying into a connection would
  // be restarting something that is deliberately off. connIntervalUnits_ is
  // the same "is the phone there" test the map header draws with
  // (src/activities/map/MapActivity.cpp:914, :1194): set in onConnect, zeroed in
  // onCentralDisconnect. No second connection-state flag for this.
  //
  // Connection parameter requests are the opposite: meaningless with nobody
  // connected (there is no handle to request against), and the only thing
  // this method has to do *while* connected -- advertising is off for the
  // duration either way. So the two are mutually exclusive branches of the
  // same connIntervalUnits_ check rather than two independent early-returns.
  if (connIntervalUnits_ != 0) {
    serviceConnParams(transferActive);
    return;
  }
  if (advertisingDown_) {
    retryAdvertising();
    return;
  }
  maybeEnterSlowAdvertising();
}

// Requests one of two connection parameter sets from the central, depending
// on whether a file transfer is moving bytes right now. Both are requests,
// not commands -- the central (Android, in practice) can ignore or override
// either, and onConnParamsUpdate() (ServerCallbacks above) logs whatever
// actually lands. docs/ble-review-2026-08.md, "Power":  "device never
// requests connection parameters... often honoured despite the header's
// pessimism; free when ignored" -- this is that request.
//
// **Never called from a NimBLE callback.** serviceAdvertising() is the only
// caller, and every activity that runs this BLE server calls it from loop()
// on the activity task, never from ServerCallbacks -- same reasoning as
// retryAdvertising()/maybeEnterSlowAdvertising() (BlePositionServer.h,
// "Advertising state" / T1.3). updateConnParams() itself does nothing
// blocking -- it queues an L2CAP signalling request and returns -- but the
// point still holds: a NimBLE callback runs on the host task, and any of this
// method's bookkeeping racing that task's own writes to connHandle_ would be
// the same class of bug this whole file's locking discipline exists to avoid.
//
// Position packets are writes FROM the phone, so slave latency does not delay
// them: the peripheral (this device) may skip a listening event, but the
// central's stack holds a pending write until the next event it actually
// keeps, not until this side happens to be listening. At 1 Hz and the idle
// set's latency of 4 (worst case ~(1+4)*50 ms = 250 ms between mandatory
// listens, computed below), the most a position write is ever delayed is a
// quarter of a second -- invisible against the map's own redraw cadence,
// which is on the order of a second even for a small partial refresh
// (docs/eink-grayscale.md).
//
// T6.2's supervision timeouts (400/600 units, 4/6 s) were measured on
// hardware to be a regression, not the improvement T6.2 assumed: 57/57
// disconnects on a live ride were gatt_status 8 (Android's GATT_CONN_TIMEOUT,
// HCI 0x08 -- supervision timeout), none from any other cause, and the
// device answered every one of them late (119 gatt_timeout paired with 119
// gatt_late, 5.9-7.2 s after issue) rather than not at all. T6.2's own
// arithmetic -- (1+latency)*maxInterval*2 -- only clears *missed connection
// events*; it says nothing about the peripheral being unavailable for
// seconds at a time, which is what a map render plus panel refresh
// (assumed worst case 10 s) actually does to it. docs/power-management.md,
// "T6.2", has the full measurement. The timeouts below are the fix.
void BlePositionServer::serviceConnParams(bool transferActive) {
  const uint16_t handle = connHandle_;
  const uint32_t now = millis();

  if (handle != connParamsLastHandle_) {
    // A new connection (this only runs while connIntervalUnits_ != 0, so
    // "new" here means a different handle, not "no connection" -- that case
    // is the early return above). The previous connection's bookkeeping does
    // not apply; the quiet clock starts now, same as if this were a fresh
    // connect with no transfer yet.
    connParamsLastHandle_ = handle;
    connParamsQuietSinceMs_ = now;
    connParamsIdleRequested_ = false;
    connParamsTransferWasActive_ = false;
  }

  if (transferActive) {
    if (!connParamsTransferWasActive_) {
      // Transfer begin: fast link, no latency, while it runs. One interval, not a
      // range: a range lets the central pick its slow end, and Android does --
      // that is what made a "fast" request halve the throughput
      // (kConnParamsFastMaxUnits, BlePositionServer.h). Supervision timeout
      // check: (1 + latency) * interval * 2 = (1+0) * 15 ms * 2 = 30 ms, against
      // a 20 s (2000 * 10 ms) timeout -- clears by over 600x.
      // See kConnParamsFastTimeoutUnits (BlePositionServer.h) for why 20 s,
      // not the 4 s T6.2 shipped with.
      g_server->updateConnParams(handle, kConnParamsFastMinUnits, kConnParamsFastMaxUnits, kConnParamsFastLatency,
                                 kConnParamsFastTimeoutUnits);
      LOG_INF("BLEPOS", "conn params: requested fast set (%u units, latency %u) for a transfer in flight",
              static_cast<unsigned>(kConnParamsFastMinUnits), static_cast<unsigned>(kConnParamsFastLatency));
      // The idle set will need to be asked for again once this transfer
      // ends -- clearing it here rather than waiting for the end transition
      // means a transfer that starts before the previous quiet window
      // finished still gets a correct re-request afterwards.
      connParamsIdleRequested_ = false;
    }
    connParamsTransferWasActive_ = true;
    return;
  }

  if (connParamsTransferWasActive_) {
    // Transfer end (complete or abandoned): restart the quiet window rather
    // than reverting immediately -- autosync can ask again within the same
    // visit, and flipping the link twice for a few seconds of gap buys
    // nothing but two more L2CAP round trips.
    connParamsQuietSinceMs_ = now;
    connParamsTransferWasActive_ = false;
  }

  if (connParamsIdleRequested_) return;
  if (now - connParamsQuietSinceMs_ < kConnParamsIdleDelayMs) return;

  // Idle set: 24-40 units (30-50 ms) interval, slave latency 4 (T6.2 shipped
  // 9; see kConnParamsIdleLatency, BlePositionServer.h, for why it was
  // lowered) -- the peripheral may skip up to 4 listening events between
  // ones it actually keeps, so the effective gap between mandatory listens
  // is (1 + 4) * the interval the central actually picks: 150 ms at the
  // 30 ms bound, 250 ms at the 50 ms bound.
  //
  // Supervision timeout check, worst case: (1 + latency) * maxInterval * 2 =
  // (1 + 4) * 50 ms * 2 = 500 ms, against the 20 s (2000 * 10 ms) timeout
  // requested below -- clears by 40x. See kConnParamsIdleTimeoutUnits
  // (BlePositionServer.h) for why 20 s, not the 6 s T6.2 shipped with: that
  // margin was never the problem -- a multi-second render/refresh stall was.
  g_server->updateConnParams(handle, kConnParamsIdleMinUnits, kConnParamsIdleMaxUnits, kConnParamsIdleLatency,
                             kConnParamsIdleTimeoutUnits);
  LOG_INF("BLEPOS", "conn params: requested idle set (%u-%u units, latency %u) after %lu ms quiet",
          static_cast<unsigned>(kConnParamsIdleMinUnits), static_cast<unsigned>(kConnParamsIdleMaxUnits),
          static_cast<unsigned>(kConnParamsIdleLatency), static_cast<unsigned long>(now - connParamsQuietSinceMs_));
  connParamsIdleRequested_ = true;
}

void BlePositionServer::resetAdvertisingPhase() {
  phaseStartMs_ = millis();
  advertisingSlow_ = false;
}

void BlePositionServer::maybeEnterSlowAdvertising() {
  if (advertisingSlow_) return;  // already switched for this window

  const uint32_t now = millis();
  // Unsigned wrap is the intended arithmetic, same as retryAdvertising()'s.
  if (now - phaseStartMs_ < kFastAdvertisingMs) return;

  NimBLEAdvertising* advertising = NimBLEDevice::getAdvertising();
  advertising->setMinInterval(kSlowMinIntervalUnits);
  advertising->setMaxInterval(kSlowMaxIntervalUnits);
  // start() is a no-op success while already advertising
  // (NimBLEAdvertising.cpp:194-197 in the vendored lib) -- it will not pick
  // up the new bounds without a stop() first.
  advertising->stop();

  // Set before the restart attempt, not after: a failed start() here is the
  // same transient "host not synced" case onDisconnect's restart already
  // guards against, and the existing advertisingDown_/retryAdvertising()
  // path (activity task, above) recovers it -- *with* the slow bounds,
  // since setMinInterval/setMaxInterval already changed them and
  // retryAdvertising() never touches them again. Leaving this false until
  // start() succeeds would instead retry this whole stop()/start() cycle
  // every tick for as long as the radio stays down.
  advertisingSlow_ = true;

  const bool started = advertising->start();
  onAdvertisingState(started);
  if (started) {
    LOG_INF("BLEPOS", "advertising: switched to slow interval (200-300 ms) after %lu ms with no phone",
            static_cast<unsigned long>(kFastAdvertisingMs));
  }
}

bool BlePositionServer::sendTransferStatus(const char* line) {
  if (!begun_ || g_transferStatusChar == nullptr || line == nullptr) return false;

  // A plain status line is short (a verdict and two numbers); a sealed one
  // from the sync channel is up to 112 characters (kPendingStatusBytes). One
  // size for both, so a line that fits here also fits the parking slot. Same
  // newline as the command channel so a receiver that concatenates
  // indications reads a normal line stream.
  char buf[kPendingStatusBytes];
  const int written = snprintf(buf, sizeof(buf), "%s\n", line);
  if (written <= 0) return false;
  const size_t length = static_cast<size_t>(written) < sizeof(buf) ? static_cast<size_t>(written) : sizeof(buf) - 1;

  // One attempt, then park -- see the header. No wait and no retry loop of any
  // kind: this runs on the NimBLE host task, and that is the task that
  // processes the confirm which would free the slot, so every millisecond
  // spent waiting here is a millisecond the thing being waited for cannot
  // happen. The old 8x25 ms loop was both too short to outlast a 3000 ms
  // command-channel confirm and 200 ms of host task held for nothing.
  //
  // Never ahead of a parked line, though: a sealed line carries the next Noise
  // nonce, and one indicated before an older parked one reaches the phone out
  // of order and fails to open there (review, 2026-11-29). So with anything
  // parked, this line parks too and flushTransferStatus() sends them in order.
  portENTER_CRITICAL(&g_mux);
  const bool queued = pendingStatusHead_ != pendingStatusTail_;
  portEXIT_CRITICAL(&g_mux);
  if (!queued && g_transferStatusChar->indicate(reinterpret_cast<const uint8_t*>(buf), length)) return true;

  // Busy, or behind a parked line: park it for flushTransferStatus() on the
  // activity task.
  portENTER_CRITICAL(&g_mux);
  bool dropped = false;
  if (pendingStatusHead_ - pendingStatusTail_ >= kPendingStatusSlots) {
    // Full. Drop the OLDEST -- a third line means the first is two verdicts
    // stale, and the newest is the one the phone still needs. Never block, and
    // never refuse the new line: this path is a write callback.
    ++pendingStatusTail_;
    dropped = true;
  }
  const size_t slot = pendingStatusHead_ % kPendingStatusSlots;
  memcpy(pendingStatus_[slot], buf, length);
  pendingStatusLen_[slot] = static_cast<uint8_t>(length);
  ++pendingStatusHead_;
  portEXIT_CRITICAL(&g_mux);

  // Outside the critical section: a log line is a serial write, not something
  // to do with interrupts off. LOG_ERR from the host task is what the
  // advertising failure path already does (onAdvertisingState).
  if (dropped) {
    LOG_ERR("BLEPOS", "transfer status buffer full, oldest line dropped; parked: %.*s", static_cast<int>(length), buf);
  } else {
    LOG_DBG("BLEPOS", "indication slot busy, parked transfer status: %.*s", static_cast<int>(length), buf);
  }
  return false;
}

void BlePositionServer::flushTransferStatus() {
  if (!begun_ || g_transferStatusChar == nullptr) return;

  // Copied out under the lock and sent outside it: indicate() reaches into the
  // NimBLE host's own locking, and taking a lock inside a critical section is a
  // crash (same rule onTransferIngest's hook copy follows).
  char buf[kPendingStatusBytes];
  size_t length = 0;
  uint32_t slot = 0;
  uint32_t gen = 0;
  portENTER_CRITICAL(&g_mux);
  if (pendingStatusHead_ != pendingStatusTail_) {
    slot = pendingStatusTail_;
    gen = pendingStatusGen_;
    length = pendingStatusLen_[slot % kPendingStatusSlots];
    memcpy(buf, pendingStatus_[slot % kPendingStatusSlots], length);
  }
  portEXIT_CRITICAL(&g_mux);
  if (length == 0) return;

  // Still busy: nothing to do about it here. One attempt per call, and the next
  // loop() tick is milliseconds away -- this must not turn into a wait on the
  // activity task either, which is what makes the buttons go dead
  // (docs/ble-review-2026-08.md, "Console flush can freeze the activity task").
  if (!g_transferStatusChar->indicate(reinterpret_cast<const uint8_t*>(buf), length)) return;

  portENTER_CRITICAL(&g_mux);
  // Only if it is still the line that was sent -- an overflow drop on the host
  // task moves the tail while the indicate above is in flight (see the header).
  // And only in the same generation: a disconnect on the host task can zero
  // the ring in that window, and with slot 0 the tail check alone would pass
  // and leave tail ahead of head -- every later line then reads "full" and the
  // flush sends stale slots for the rest of the screen (review, 2026-11-29).
  if (pendingStatusGen_ == gen && pendingStatusTail_ == slot) ++pendingStatusTail_;
  portEXIT_CRITICAL(&g_mux);
  LOG_DBG("BLEPOS", "parked transfer status sent: %.*s", static_cast<int>(length), buf);
}

}  // namespace freeink

#else  // !FREEINK_CAP_BLE_PERIPHERAL -- stub bodies, no BLE code linked.

namespace freeink {

bool BlePositionServer::begin(const char*) { return false; }
void BlePositionServer::end() {}
bool BlePositionServer::getLatest(PositionUpdate&) const { return false; }
void BlePositionServer::onWriteIngest(const uint8_t*, size_t) {}
bool BlePositionServer::localTimeNow(uint32_t&) const { return false; }
bool BlePositionServer::utcNow(uint32_t&) const { return false; }
void BlePositionServer::onCommandIngest(const uint8_t*, size_t) {}
void BlePositionServer::onClientInfoIngest(const uint8_t*, size_t) {}
bool BlePositionServer::clientVersion(char* out, size_t max) const {
  // Still null-terminates: a caller that ignores the false and prints the
  // buffer anyway gets an empty string, not whatever was on its stack.
  if (out && max > 0) out[0] = '\0';
  return false;
}
size_t BlePositionServer::readCommandBytes(char*, size_t) { return 0; }
bool BlePositionServer::sendCommandReply(const char*) { return false; }
bool BlePositionServer::sendCommandBlock(const char*, size_t) { return false; }
void BlePositionServer::setTransferHooks(const TransferHooks&) {}
bool BlePositionServer::sendTransferStatus(const char*) { return false; }
void BlePositionServer::flushTransferStatus() {}
void BlePositionServer::onTransferIngest(const uint8_t*, size_t) {}
void BlePositionServer::onTransferSubscribe(bool) {}
void BlePositionServer::onCommandSubscribe(bool) {}
void BlePositionServer::onMtuChanged(uint16_t) {}
void BlePositionServer::onConnIntervalChanged(uint16_t) {}
void BlePositionServer::onConnHandleChanged(uint16_t) {}
void BlePositionServer::onCentralDisconnect() {}
void BlePositionServer::onAdvertisingState(bool) {}
void BlePositionServer::resetAdvertisingPhase() {}
void BlePositionServer::retryAdvertising() {}
void BlePositionServer::serviceAdvertising(bool) {}
int8_t BlePositionServer::rssi() const { return 0; }

}  // namespace freeink

#endif  // FREEINK_CAP_BLE_PERIPHERAL
