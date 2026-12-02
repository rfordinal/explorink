#pragma once

#include <HalStorage.h>

#include <cstdint>

#include "WalletAsset.h"
#include "WalletCrypto.h"
#include "WalletError.h"
#include "WalletManifestParser.h"
#include "WalletManifestReader.h"
#include "WalletUnsealed.h"

class GfxRenderer;

// The card side of the wallet: the manifest v3 files, and one asset into the
// framebuffer.
//
// Read-only by construction. There is no write, rename, delete or truncate path
// anywhere in this file or in the two activities above it, and there must never
// be one: the card is the only offline copy of a rider's documents, and a device
// that can destroy it is worse than one that cannot show it
// (../../../docs/wallet-viewer.md).
namespace wallet {

// The wallet's files on the card (manifest v3, T-2124): the root and its backup
// are WalletCrypto.h's kWalletIndexPath / kWalletIndexBakPath, the list pages
// and chunks live under kWalletListDir / kWalletChunkDir.

// Translated one-line reason, for the empty state and the missing-asset screen.
// PanelMismatch is deliberately absent here: it needs two geometries in the
// sentence, so the screen builds that line itself.
const char* errorText(Error error);

// The panel this device actually has, read off the live renderer. Never a
// constant (WalletAsset.h, PanelGeometry).
PanelGeometry livePanel(const GfxRenderer& renderer);

// True when the card carries a wallet -- `index.enc` or, when an install was
// cut in half, `index.bak`. A card only ever holds the sealed form (T-2124,
// decision 6); the name is kept because "is there a wallet behind the key" is
// what its callers ask.
bool treeIsEncrypted();

// True when the card holds a pre-v3 wallet (`manifest.enc`, `manifest.bak` or
// `manifest.json`). Nothing reads those any more; the screen says "send it again
// from the phone" instead of "empty", because the documents are not lost -- the
// phone holds them.
bool cardHoldsOldWallet();

// True when the list last read came from `index.bak` instead of `index.enc` --
// an install that was cut between its two renames. The browse
// screen says so on the panel: a rider shown a list that is one sync old has to
// be told, and the next completed sync clears it by itself.
bool readingBackupManifest();

// Opens the root at `rootFile` and every list page and chunk it reaches, through
// the same reader the browse path uses. True only when every one authenticates,
// hashes to its name and parses. **The proof an install needs before it swaps**
// (docs/tasks/T-2124.md, "Install and sweep"): the phone's ledger is not the
// card, so the device checks the card itself. `missingId` names the first file
// that failed, for `ERR missing <id>`. Read-only, like everything in this file.
bool verifyTreeAt(const char* rootFile, char missingId[kFileIdBufBytes], Error& error);

// Opens one sealed list page or chunk at `path` (an install's `.part`, or a name
// already on the card) as the file `idHex` of `kind`: tag, name and parse.
bool verifySealedFileAt(const char* path, ManifestKind kind, const char* idHex, Error& error);

// Hands the CPU back (vTaskDelay(1)) once 100 ms have passed since it last did,
// on one clock shared by every caller. The root install and the unsealed walk
// run inside the NimBLE host task's write callback, and the 5 s task watchdog
// watches the idle task, which only runs when that task blocks (T-2127).
void yieldIfDue();

// Calls `visit` for every list page and chunk the root at `rootFile` reaches.
// False on any failure, with `error` saying which -- the sweep runs only on a
// complete picture (docs/tasks/T-2124.md, "Install and sweep").
bool forEachReachableAt(const char* rootFile, RefSink visit, Error& error, bool* rootFailed = nullptr);

// Walks /explorink/wallet's shard directories and counts the assets whose 32-byte
// header parses, plus how many of those are machine codes. No key needed and no
// manifest consulted -- headers are cleartext.
//
// This is the honest half of brief 32's recovery: it can say **what the card
// holds**, so a broken manifest never reads as an empty wallet. It cannot rebuild
// the manifest, because the header carries no item or page id -- see
// docs/wallet-sync.md. Recovery proper is a resync from the phone, which is the
// authority (brief 43).
void countCardAssets(uint16_t& assets, uint16_t& codes);

// What the card holds that the phone has to send again, as the filter the
// root's `OK` carries (WalletUnsealed.h has the format and why). Reads every
// chunk in m/ and opens only the assets they name, so an orphan never counts.
// True when a bin is set; `scan` keeps the filter and the counts for the
// caller's log line. Read-only.
bool cardUnsealedFilter(UnsealedScan& scan);

// readAssetHeaderBytes() lives in WalletAsset.h, header-only, so the host test
// reaches the same function every device reader calls.

// One window of one 1bpp plane, row by row, straight into `dest`.
//
// The whole seek-read-decrypt arithmetic of a page-image window, in one place,
// because there are two callers of it and they must not drift: the 1bpp page
// reader (one plane, `planeBase` 0) and the grey page reader (three planes, one
// `planeBase` each -- ../../../docs/wallet-grey.md).
//
// `planeBase` is a PAYLOAD offset, not a file offset: `headerBytes` -- the asset's
// own AssetHeader::payloadOffset(), 32 for EWA1 and 48 for EWA2 -- is added for
// the seek and left out of the CTR offset, because the keystream is indexed from
// the first byte of the payload. Getting that one wrong decrypts to noise out of
// phase, which looks like a wrong key.
//
// `encrypted` false means the asset is cleartext and no key is touched. True
// borrows the session key per row, after that row's read; a lock between rows
// ends with Error::Locked. `dest` rows are `destRowBytes` apart, which is the
// panel's stride; `srcRowBytes` is the image's, which is larger.
bool readPlaneWindow(HalFile& file, bool encrypted, const uint8_t iv[kAssetIvLen], uint32_t headerBytes,
                     uint32_t planeBase, uint32_t srcRowBytes, uint32_t xByte, uint32_t y, uint32_t rows, uint8_t* dest,
                     uint32_t destRowBytes, Error& error);

// Reads a page image's whole payload once, decrypts it a chunk at a time and
// checks that the plaintext hashes to the header's sha256 prefix. Called by both
// page readers on open, before any window reaches the panel.
//
// **Why a windowed reader needs a whole-file check after all (T-2103).** The
// readers used to skip it on the reasoning that a wrong key could not reach a
// page: the manifest naming the asset would not have authenticated. That holds
// for the manifest and not for the asset file behind it. On 2026-12-01 an X3
// listed a 50-document wallet whose index was fine, and every page was the
// phone's EWA1 copied over Wi-Fi -- decrypted under the device's key, every check
// passed, and the panel drew noise with no error. The EWA1 gate
// (AssetSource::Card) closes that case; this closes the class: an EWA2 the
// device cannot open -- one sealed under another key, bytes altered or damaged
// on the card -- says "did not decrypt" instead of drawing static, which to a
// rider is a broken panel. Whole-screen tiles and codes already had the
// equivalent check in readWholeScreen().
//
// **What it does not catch: a whole sealed file under the wrong name.** An EWA2's
// IV is its own nonce and the check compares the file with its own header, so
// asset A copied over B's `.dat`, or an older sealed B put back, opens cleanly
// and draws A. Only someone with the card in a reader can do that now that Wi-Fi
// is gated. Binding the asset id or the manifest's hash into the check is
// T-2126 (review round 3, 2026-12-02).
//
// Leaves the file position undefined; every window read seeks. Hands the CPU
// back every ~100 ms, so a multi-second grey page cannot trip the task watchdog.
// Error::NoMemory when not even 512 bytes of scratch are free.
bool verifyPagePayload(HalFile& file, const AssetHeader& header, bool encrypted, const uint8_t iv[kAssetIvLen],
                       Error& error);

struct Store {
  // Fills `out` with up to `max` rows starting at display row `first`. `total`
  // counts every document in the wallet, so the browse screen can page through
  // all of them -- v3 has no ceiling on the count (T-2124).
  //
  // The manifest's declared panel is checked against the live one **first**, and
  // a mismatch refuses the whole wallet with Error::PanelMismatch -- one asset
  // set per wallet, so if the set is for another device none of it can be drawn.
  // `declared` is filled in whenever the manifest parsed, so the screen can name
  // both panels in the message.
  static bool listItems(uint32_t first, ItemEntry* out, uint16_t max, const GfxRenderer& renderer, uint16_t& stored,
                        uint32_t& total, DeclaredPanel& declared, Error& error);

  // One item's codes: how many it has across all its pages, and the one at
  // `codeIndex`. Re-run per screen, same reasoning as lookupPage().
  //
  // `codeIndex` out of range is not an error for the count -- a caller asking
  // only "does this item have codes" passes 0 and reads `out.codeCount`.
  static bool lookupCode(int itemIndex, int codeIndex, CodeLookup& out, Error& error);

  // One item, one page: the grid of all three levels, the requested level's
  // whole-page image if it has one, and the assetId of the named tile. Re-run per
  // screen; see WalletManifestParser.h for why that is cheaper than caching.
  //
  // Succeeds when the level offers *either* source. A level with a page image
  // need carry no tile assets at all, and a card generated before design B
  // carries only tiles -- both must open.
  static bool lookupPage(int itemIndex, int pageIndex, Level level, uint8_t col, uint8_t row, PageLookup& out,
                         Error& error);

  // Open, skip the 32-byte header, read the payload straight into the
  // framebuffer, and hand back the header. No scratch buffer exists anywhere on
  // this path: the destination is the framebuffer itself, so a screen costs zero
  // extra RAM. Same move as the sleep frame (src/main.cpp:216-234).
  //
  // The caller refreshes; this function never touches the panel.
  static bool loadAssetIntoFrameBuffer(const char* assetId, GfxRenderer& renderer, AssetHeader& header, Error& error);

  // One machine code into the framebuffer, **hashed before it can be shown**.
  //
  // Same single read as loadAssetIntoFrameBuffer() -- and then the sha256 of the
  // bytes now sitting in the framebuffer, against the manifest's hash (or the
  // header's 8-byte prefix where the manifest states none). Nothing is drawn: the
  // caller refreshes only if this returned true, so a payload that fails the hash
  // never reaches the panel.
  //
  // Hashing the framebuffer rather than re-reading the file is what makes this
  // one read instead of two: the payload *is* the framebuffer, so the bytes to
  // hash are already in RAM. ~8 ms of CPU against ~65 ms of card
  // (docs/wallet-viewer.md, "Why the hash is checked here and nowhere else").
  static bool loadCodeIntoFrameBuffer(const CodeEntry& code, GfxRenderer& renderer, AssetHeader& header, Error& error);
};

// One open whole-page image, and an arbitrary window blitted out of it.
//
// The file stays open across presses. That is not an optimisation, it is what was
// measured: 282.8 ms for a window with the file already open
// (../../../docs/wallet-viewer.md, "Measured on the X4"). Reopening per frame is
// unmeasured cost, so the design does not do it.
//
// Row by row, straight into the framebuffer: 480 seeks and 480 reads of the
// panel's rowBytes. No scratch buffer for the image exists here either -- in
// panel-native order a horizontal pan is pure row selection and a vertical pan is
// a byte offset inside the row, so an 8-aligned window needs no bit rotation and
// nothing to transform it in.
class PageReader {
 public:
  PageReader() = default;
  ~PageReader() { close(); }
  PageReader(const PageReader&) = delete;
  PageReader& operator=(const PageReader&) = delete;

  // Opens `page.assetId` and validates it against the manifest's promise and
  // against the window fitting. A second call for the same assetId is a no-op, so
  // a pan does not reopen anything.
  bool open(const PageImageSpec& page, const GfxRenderer& renderer, Error& error);
  void close();
  bool isOpen() const { return open_; }
  const PageImageSpec& spec() const { return spec_; }
  const AssetHeader& header() const { return header_; }

  // Blits the window whose top-left is (x, y) in native pixels. x must be a
  // multiple of 8 -- the caller clamps with clampWindowOrigin()/maxWindowX(),
  // which cannot produce anything else, so an unaligned x here is a bug and is
  // refused rather than rounded.
  bool readWindow(uint32_t x, uint32_t y, GfxRenderer& renderer, Error& error);

 private:
  HalFile file_;
  PageImageSpec spec_;
  AssetHeader header_;
  bool open_ = false;
  // Built once on open() and reused for every row: the IV depends on the asset and
  // its version, not on the window. Only the CTR *offset* changes per row.
  bool encrypted_ = false;
  uint8_t iv_[kAssetIvLen] = {0};
};

}  // namespace wallet
