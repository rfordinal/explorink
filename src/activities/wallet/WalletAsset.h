#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "GrayShade.h"
#include "WalletSha256.h"

// One wallet asset = one whole screen, already in panel-native byte order.
//
// The laptop-side generator rotates, scales, dithers and packs; the device
// rotates nothing. So the whole display path for a screen is: open, read the
// header (32 bytes, or 48 for an asset this device sealed -- kAssetMagicSealed),
// read `rawLen` bytes straight into the framebuffer,
// refresh. See ../../../docs/wallet-viewer.md.
//
// Header-only on purpose: the header parse and the assetId -> path mapping are
// pure byte work with no Storage, no renderer and no globals, so the host test
// (test/wallet) links them without dragging the firmware in -- same reason
// MapTilePath.h is header-only.

namespace wallet {

// Bytes on the card before the payload starts.
inline constexpr size_t kAssetHeaderBytes = 32;

// "EWA1" -- ExplorInk Wallet Asset, format 1. What every sender writes and
// what crosses the wire: a 32-byte header, then the payload.
inline constexpr uint8_t kAssetMagic[4] = {'E', 'W', 'A', '1'};

// "EWA2" -- an asset **this device sealed** (T-2114). The EWA1 header with
// the magic changed, then 16 more bytes: a 12-byte nonce from the sealer's own
// RNG and 4 reserved zero bytes. The IV is that nonce and nothing else
// (WalletCrypto.h, buildAssetIvFromNonce).
//
// **Why the header grew rather than reusing a field.** The keystream must not
// be derived from anything the sender supplies: a sender who copies a victim
// asset's cleartext prefix and version into its own header otherwise gets its
// known plaintext encrypted under the victim's keystream, and the `.part` it
// leaves on the card -- clusters FAT frees without zeroing -- XORs back to the
// victim document with no key. The 32-byte header has 2 free bytes; the 8-byte
// hash prefix is still needed by the machine-code check and by the header scan.
// So the nonce gets bytes of its own.
//
// **Why a new magic and not only a flag.** Firmware older than this reads
// EWA1 and does not know the header is longer; a flag it has never heard of
// would let it decrypt from the wrong offset with the wrong IV and draw noise
// with no error. A magic it does not know is refused as a bad asset. Downgrading
// a board after it sealed EWA2 assets therefore shows "bad asset", never a
// garbage document.
//
// The attack is run, not argued, in test/wallet/WalletIngestTest.cpp,
// `AForgedPrefixDoesNotReplayTheVictimsKeystream`: against the EWA1 sealer it
// recovered all 3,000 blocks of a 48 KB tile, 2026-11-28.
inline constexpr uint8_t kAssetMagicSealed[4] = {'E', 'W', 'A', '2'};
inline constexpr size_t kSealedAssetHeaderBytes = 48;
// The bigger of the two, for a reader's stack buffer.
inline constexpr size_t kAssetHeaderMaxBytes = kSealedAssetHeaderBytes;
inline constexpr size_t kAssetNonceLen = 12;
inline constexpr size_t kAssetNonceOffset = 32;

// An assetId is 16 lowercase hex characters; the file lives in a directory
// named by its first two.
inline constexpr size_t kAssetIdLen = 16;
inline constexpr size_t kAssetIdBufBytes = kAssetIdLen + 1;

inline constexpr const char* kWalletDir = "/explorink/wallet";
// "/explorink/wallet/" + 2 + "/" + 16 + ".dat" + NUL
inline constexpr size_t kAssetPathBufBytes = 64;

enum class AssetType : uint8_t {
  Unknown = 0,
  Fit = 1,
  DetailTile = 2,
  OneToOneTile = 3,
  MachineCode = 4,
  // Design B: one whole-page image per level, panel-native order, and the device
  // blits an arbitrary window out of it. The pan step is a fraction of the view
  // instead of a whole screen (../../../docs/wallet-viewer.md, "Design B").
  PageImage = 5,
  // P2b grey. Both carry page-image geometry -- the whole page, not the panel --
  // and both describe the same four levels. They differ in what a reader has to
  // do with the bytes (../../../docs/wallet-grey.md).
  //
  // 2 bits per pixel, 4 pixels per byte, MSB-first, 0 = black, 1 = dark grey,
  // 2 = light grey, 3 = white, row stride (width + 3) / 4. Legible as an image,
  // and the form the host preview renders into a four-level PNG. **The device
  // does not draw this one**: turning it into panel planes would cost a pass of
  // bit shuffling per band on top of the read, and GreyPlanes already carries
  // the result.
  PageImageGrey = 6,
  // The baked form, and the one the device draws: the BW base frame, then the
  // LSB plane, then the MSB plane, concatenated. Three 1bpp planes, each
  // `rowBytes` x `nativeHeight`, all in the same panel-native order as every
  // other asset -- so a window out of plane 0 is what displayGrayscaleBase()
  // wants and a band out of planes 1 and 2 is what writeGrayscalePlaneStrip()
  // wants, with no per-band render in between.
  GreyPlanes = 7,
};

// Which of the three zoom levels a screen belongs to. Deliberately separate
// from AssetType: the level is what the viewer is showing, the type is what the
// file claims to be, and a mismatch is a malformed asset.
enum class Level : uint8_t { Fit = 0, Detail = 1, OneToOne = 2 };
inline constexpr uint8_t kLevelCount = 3;

struct AssetHeader {
  AssetType assetType = AssetType::Unknown;
  uint8_t bitDepth = 0;
  uint8_t tileCol = 0;
  uint8_t tileRow = 0;
  uint16_t width = 0;
  uint16_t height = 0;
  uint32_t rawLen = 0;
  uint32_t version = 0;
  uint8_t flags = 0;
  uint8_t presentation = 0;
  // First 8 bytes of the sha256 of the payload. Checked for a **machine code**
  // and for nothing else: a garbage document tile is cosmetic, a garbage barcode
  // is a rider at a gate with a pass that will not scan
  // (docs/wallet-viewer.md, "Why the hash is checked here and nowhere else").
  // The manifest's full hash wins where it has one; this prefix is the fallback.
  uint8_t sha256Prefix[kSha256PrefixBytes] = {0};
  // EWA2 only: the sealer's nonce. All zero and unused on an EWA1 asset.
  uint8_t nonce[kAssetNonceLen] = {0};
  // Where the payload starts in the file: 32 for EWA1, 48 for EWA2. Every
  // seek into the payload goes through payloadOffset(), never through a
  // constant and never through this field directly -- a
  // reader that added 32 to an EWA2 offset would decrypt 16 bytes off and draw
  // a shifted, noisy page with every check passing.
  uint8_t headerBytes = kAssetHeaderBytes;

  size_t payloadOffset() const { return headerBytes; }
  bool sealedByDevice() const { return headerBytes == kSealedAssetHeaderBytes; }
};

// flags bit 0: payload is encrypted. Always 0 in P1; a set bit is refused
// rather than drawn, because the bytes would be noise on the panel.
inline constexpr uint8_t kFlagEncrypted = 0x01;

// flags bit 1: the CTR IV is derived from this payload's own sha256 prefix
// rather than from the assetId. Read here rather than assumed, so an encrypted
// card written before 2026-11-23 still decrypts
// (../../../docs/wallet-crypto.md, "The IV follows the bytes").
//
// **Set by the phone (android `WalletCrypto.kt`, `FLAG_CONTENT_IV`), and by
// this device between T-2095 and T-2114 -- since T-2114 it clears this bit and
// writes EWA2 with kFlagNonceIv instead. NOT by
// `tools/walletgen.py --key`** on the parent's `master`, which still writes the legacy assetId form --
// correct and readable, but the old rule. Said here with the names because this
// comment used to claim "every generator", which was never true of the laptop
// one and would send somebody looking for a bug that is not there.
//
// **Why it had to change.** An assetId is a hash of the recipe -- panel, item,
// page, type, index, version -- and carries **no content**, which is what makes
// delta sync fall out of the arithmetic (android WalletStore.addItem). The IV
// was that same id plus a version nothing incremented, so re-rendering a
// document whose title and source filenames had not changed produced new bytes
// under the **same keystream**. Two such cards, and C1 xor C2 is P1 xor P2.
// The payload's hash is already in this header, in clear, so the IV costs
// nothing new and changes whenever the bytes do.
inline constexpr uint8_t kFlagContentIv = 0x02;

// flags bit 2: the CTR IV is the header's own nonce (EWA2, T-2114). Set on
// every EWA2 asset and on nothing else; parseAssetHeader() refuses either half
// of that pairing without the other, so the magic (which says how long the
// header is) and the flag (which says which IV) cannot disagree.
inline constexpr uint8_t kFlagNonceIv = 0x04;

// 1 bpp is every document tile and every 1bpp page image. bitDepth 2 means the
// asset describes the panel's four grey levels -- assetType 6 stores them 2 bits
// to a pixel, assetType 7 stores them as three 1bpp planes, and both say 2,
// because the depth field describes the *picture*, not the stride of one plane
// (../../../docs/wallet-grey.md, "Both grey types say bitDepth 2").
inline constexpr uint8_t kBitDepth1 = 1;
inline constexpr uint8_t kBitDepth2 = 2;

// --- Grey levels and the plane encoding ------------------------------------
//
// The stored 2bpp value, dark to light. Same numbering as the renderer's own
// bitmap decode (lib/GfxRenderer/GfxRenderer.cpp:446-459) and as the format doc
// (parent repo docs/wallet-format.md, section 5): 0 = black, 3 = white.
//
// GrayShade is the firmware's own name for the same four levels and numbers them
// the other way round (how much ink). The two are mapped here, once, so nothing
// downstream reinvents the table -- and the plane bits below come out of
// GrayShade.h's constexpr encoding rather than being written a second time.
inline constexpr uint8_t kGreyValueBlack = 0;
inline constexpr uint8_t kGreyValueDarkGray = 1;
inline constexpr uint8_t kGreyValueLightGray = 2;
inline constexpr uint8_t kGreyValueWhite = 3;
inline constexpr uint8_t kGreyValues = 4;

constexpr GrayShade greyShadeFromValue(const uint8_t value) {
  switch (value & 0x3) {
    case kGreyValueBlack:
      return GrayShade::Black;
    case kGreyValueDarkGray:
      return GrayShade::DarkGray;
    case kGreyValueLightGray:
      return GrayShade::LightGray;
    default:
      return GrayShade::White;
  }
}

constexpr uint8_t greyValueFromShade(const GrayShade shade) {
  switch (shade) {
    case GrayShade::Black:
      return kGreyValueBlack;
    case GrayShade::DarkGray:
      return kGreyValueDarkGray;
    case GrayShade::LightGray:
      return kGreyValueLightGray;
    case GrayShade::White:
      return kGreyValueWhite;
  }
  return kGreyValueWhite;
}

// The three planes of a GreyPlanes asset, in file order.
enum class GreyPlane : uint8_t { Base = 0, Lsb = 1, Msb = 2 };
inline constexpr uint8_t kGreyPlaneCount = 3;

// The bit a level sets in each plane. **Two different conventions meet here and
// both are load-bearing:**
//
//   Base  -- the framebuffer's: bit 1 = white, bit 0 = ink. Black AND both greys
//            are ink, because a grey pixel is a black pixel the planes lighten
//            (docs/eink-grayscale.md). Lose the planes and grey reads black.
//   Lsb / Msb -- the controller's: bit 1 = nudge this pixel. That is what
//            clearScreen(0x00) plus drawPixel(state=false) leaves in the strip
//            scratch GrayscaleFrame streams (GfxRenderer.cpp:452-457), so a
//            baked plane must hold exactly the same bits.
//
// Msb is set for both greys (the superset), Lsb only for dark grey.
constexpr bool greyPlaneBit(const GrayShade shade, const GreyPlane plane) {
  switch (plane) {
    case GreyPlane::Base:
      return !grayInks(shade, GrayPass::Base);
    case GreyPlane::Lsb:
      return grayInks(shade, GrayPass::Lsb);
    case GreyPlane::Msb:
      return grayInks(shade, GrayPass::Msb);
  }
  return false;
}

// The reverse: the level three plane bits encode. Nothing on the device needs it
// -- the device streams the planes without looking at them -- but the host
// preview and the tests do, and it must be the exact inverse of the table above
// or a byte-layout bug hides.
constexpr uint8_t greyValueFromPlaneBits(const bool baseBit, const bool lsbBit, const bool msbBit) {
  if (baseBit) return kGreyValueWhite;  // white: no ink, no nudge
  if (!msbBit) return kGreyValueBlack;  // ink, never nudged
  return lsbBit ? kGreyValueDarkGray : kGreyValueLightGray;
}

// Row strides. A 2bpp row packs 4 pixels to a byte; a plane row packs 8.
constexpr uint32_t greyRowBytes2bpp(const uint32_t width) { return (width + 3u) / 4u; }
constexpr uint32_t greyPlaneRowBytes(const uint32_t width) { return (width + 7u) / 8u; }

// --- A plane out of a 2bpp row (assetType 6, T-196) ------------------------
//
// The whole-page 2bpp grey is windowed like the 1bpp page image, and the panel
// still wants three 1bpp planes per screen. One 2bpp byte holds four pixels, MSB
// first (pixel x in bits 6 - 2*(x & 3), walletgen.pack2bpp), so it yields four
// plane bits; two source bytes make one plane byte. The nibble table is computed
// at compile time from greyPlaneBit(), so the encoding is written once, here and
// in GrayShade.h, never a third time.
constexpr uint8_t greyNibbleFor(const uint8_t src, const GreyPlane plane) {
  uint8_t out = 0;
  for (int i = 0; i < 4; ++i) {
    const uint8_t value = static_cast<uint8_t>((src >> (6 - 2 * i)) & 0x3);
    out = static_cast<uint8_t>((out << 1) | (greyPlaneBit(greyShadeFromValue(value), plane) ? 1 : 0));
  }
  return out;
}

struct GreyNibbleTable {
  uint8_t v[kGreyPlaneCount][256];
};

constexpr GreyNibbleTable makeGreyNibbleTable() {
  GreyNibbleTable t{};
  for (uint8_t p = 0; p < kGreyPlaneCount; ++p) {
    for (int b = 0; b < 256; ++b) t.v[p][b] = greyNibbleFor(static_cast<uint8_t>(b), static_cast<GreyPlane>(p));
  }
  return t;
}

// 768 bytes in flash: a whole screen is 48,000 plane bytes per plane, and a
// per-pixel switch would cost a branch per bit on the pan path (docs/wallet-viewer.md).
inline constexpr GreyNibbleTable kGreyNibbles = makeGreyNibbleTable();

// `planeBytes` plane bytes from 2 * planeBytes source bytes.
inline void greyImageRowToPlane(const uint8_t* src2bpp, uint8_t* dst, const uint32_t planeBytes,
                                const GreyPlane plane) {
  const uint8_t* lut = kGreyNibbles.v[static_cast<uint8_t>(plane)];
  for (uint32_t i = 0; i < planeBytes; ++i) {
    dst[i] = static_cast<uint8_t>((lut[src2bpp[2 * i]] << 4) | lut[src2bpp[2 * i + 1]]);
  }
}

inline uint16_t readLe16(const uint8_t* p) {
  return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8));
}

inline uint32_t readLe32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

// The write half of readLe32, for the one place this tree builds a header
// rather than parsing one: the manifest envelope a device seals (WalletCrypto.h,
// buildManifestEnvelope). Written out rather than memcpy'd from a uint32_t so the
// byte order is the format's and not the chip's.
inline void writeLe32(uint8_t* p, const uint32_t value) {
  p[0] = static_cast<uint8_t>(value & 0xFF);
  p[1] = static_cast<uint8_t>((value >> 8) & 0xFF);
  p[2] = static_cast<uint8_t>((value >> 16) & 0xFF);
  p[3] = static_cast<uint8_t>((value >> 24) & 0xFF);
}

// Structural parse only: magic and length. Whether the payload fits *this*
// panel is a separate question the reader asks against the live framebuffer
// size, because the panel is not the same on every device in the line
// (BoardConfig.h:670,685-690 is the X4's 800x480; X3 is its own).
//
// `len` is how many header bytes the caller has. An EWA2 header needs 48; a
// caller that read 32 asks assetHeaderBytesFor() how many more to read.
inline bool parseAssetHeader(const uint8_t* bytes, size_t len, AssetHeader& out) {
  if (bytes == nullptr || len < kAssetHeaderBytes) return false;
  const bool sealed = std::memcmp(bytes, kAssetMagicSealed, sizeof(kAssetMagicSealed)) == 0;
  if (!sealed && std::memcmp(bytes, kAssetMagic, sizeof(kAssetMagic)) != 0) return false;
  if (sealed && len < kSealedAssetHeaderBytes) return false;
  // The magic says how long the header is, bit 2 says which IV. They are one
  // fact stated twice, so a header where they disagree is not one any writer
  // produced. bit 1 (the content IV) never rides along on EWA2: one IV rule
  // per asset, or a reader picks the wrong one and draws noise.
  const uint8_t flags = bytes[20];
  const bool nonceIv = (flags & kFlagNonceIv) != 0;
  if (sealed != nonceIv) return false;
  if (sealed && ((flags & kFlagEncrypted) == 0 || (flags & kFlagContentIv) != 0)) return false;

  out.assetType = static_cast<AssetType>(bytes[4]);
  out.bitDepth = bytes[5];
  out.tileCol = bytes[6];
  out.tileRow = bytes[7];
  out.width = readLe16(bytes + 8);
  out.height = readLe16(bytes + 10);
  out.rawLen = readLe32(bytes + 12);
  out.version = readLe32(bytes + 16);
  out.flags = bytes[20];
  out.presentation = bytes[21];
  // bytes[22..23] reserved.
  std::memcpy(out.sha256Prefix, bytes + 24, sizeof(out.sha256Prefix));
  if (sealed) {
    std::memcpy(out.nonce, bytes + kAssetNonceOffset, sizeof(out.nonce));
    // bytes[44..47] reserved. Written as zero, deliberately NOT checked: a
    // reader that refused non-zero here would make them unusable as a later
    // version gate without breaking every card this build can read.
  } else {
    std::memset(out.nonce, 0, sizeof(out.nonce));
  }
  out.headerBytes = static_cast<uint8_t>(sealed ? kSealedAssetHeaderBytes : kAssetHeaderBytes);
  return true;
}

// How long the header that starts with these bytes is: 32 (EWA1), 48 (EWA2),
// or 0 for neither. Needs only the 4 magic bytes, so a reader reads 32, asks,
// and reads the rest -- one rule for every call site instead of each one
// knowing the layout.
inline size_t assetHeaderBytesFor(const uint8_t* bytes, size_t len) {
  if (bytes == nullptr || len < sizeof(kAssetMagic)) return 0;
  if (std::memcmp(bytes, kAssetMagic, sizeof(kAssetMagic)) == 0) return kAssetHeaderBytes;
  if (std::memcmp(bytes, kAssetMagicSealed, sizeof(kAssetMagicSealed)) == 0) return kSealedAssetHeaderBytes;
  return 0;
}

// Reads an asset's whole header -- 32 bytes for EWA1, 48 for a device-sealed
// EWA2 -- into `raw` and sets `len` to how many it holds. False on a short read
// or a magic that is neither. One function for every reader, so no call site
// has to know the header can be two lengths. Leaves the file positioned at the
// first payload byte, which the whole-screen read relies on: it reads straight
// on with no seek (WalletStore.cpp, loadAssetIntoFrameBuffer).
//
// A template over the file type, not a HalFile function, for one reason: the
// host test (WalletTest, AssetHeaderReadsTheRightLength) drives this exact code
// with an in-memory file. Before that, every device reader of the header was
// covered by the hardware pass alone. One instantiation on the device.
template <typename File>
bool readAssetHeaderBytes(File& file, uint8_t (&raw)[kAssetHeaderMaxBytes], size_t& len) {
  len = 0;
  if (file.read(raw, kAssetHeaderBytes) != static_cast<int>(kAssetHeaderBytes)) return false;
  const size_t want = assetHeaderBytesFor(raw, kAssetHeaderBytes);
  if (want == 0) return false;
  if (want > kAssetHeaderBytes) {
    const size_t rest = want - kAssetHeaderBytes;
    if (file.read(raw + kAssetHeaderBytes, rest) != static_cast<int>(rest)) return false;
  }
  len = want;
  return true;
}

inline bool isHexDigit(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

// 16 hex characters and nothing else. Enforced before the id ever reaches a
// path, so a manifest cannot name a file outside the wallet directory: no '/',
// no '.', no '..' survives this check.
inline bool isValidAssetId(const char* assetId) {
  if (assetId == nullptr) return false;
  // Scan to the terminator, never past it: a 15-character id must not cause a
  // read of the 17th byte of a 16-byte buffer.
  size_t i = 0;
  for (; assetId[i] != '\0'; ++i) {
    if (i >= kAssetIdLen) return false;
    if (!isHexDigit(assetId[i])) return false;
  }
  return i == kAssetIdLen;
}

// Builds "<root>/<first 2 of id>/<id>.dat". False for an id that is not 16 hex
// characters, or a buffer that would not hold the path.
//
// The root is a parameter so the host preview tool (test/wallet_preview) walks a
// generated tree in a temp directory through the *same* shard-and-name mapping
// the device uses on the card. One mapping, two roots.
inline bool buildAssetPathIn(const char* root, const char* assetId, char* out, size_t outLen) {
  if (out == nullptr || root == nullptr || !isValidAssetId(assetId)) return false;
  const size_t rootLen = std::strlen(root);
  const size_t needed = rootLen + 1 /* '/' */ + 2 + 1 /* '/' */ + kAssetIdLen + 4 /* ".dat" */ + 1;
  if (outLen < needed) return false;

  size_t at = 0;
  std::memcpy(out + at, root, rootLen);
  at += rootLen;
  out[at++] = '/';
  out[at++] = assetId[0];
  out[at++] = assetId[1];
  out[at++] = '/';
  std::memcpy(out + at, assetId, kAssetIdLen);
  at += kAssetIdLen;
  std::memcpy(out + at, ".dat", 4);
  at += 4;
  out[at] = '\0';
  return true;
}

// On the card: "/explorink/wallet/<first 2 of id>/<id>.dat".
inline bool buildAssetPath(const char* assetId, char* out, size_t outLen) {
  return buildAssetPathIn(kWalletDir, assetId, out, outLen);
}

// The panel an asset was built for, and the panel it is being drawn on.
//
// Never a constant. 48,000 bytes is the X4 (800x480, 100 B/row); the X3 is
// 792x528 at 99 B/row = 52,272 bytes
// (freeink-sdk/libs/display/FreeInkDisplay/include/FreeInkDisplay.h:47-54). The
// device fills this in from the live renderer; the host preview fills it in from
// its --panel flag. Same struct, same checks, both sides.
struct PanelGeometry {
  uint16_t width = 0;
  uint16_t height = 0;
  uint16_t rowBytes = 0;
  uint32_t bufferBytes = 0;
};

// The two panels that exist today, for the preview tool and the tests. The
// device never uses these -- it reads the live renderer.
inline constexpr PanelGeometry kPanelX4 = {800, 480, 100, 48000};
inline constexpr PanelGeometry kPanelX3 = {792, 528, 99, 52272};
// LilyGo T5 S3 Pro. The same numbers as PANELS["t5s3"] in tools/walletgen.py;
// its framebuffer is 64,800 B and CMD:SCREENSHOT returns exactly that.
inline constexpr PanelGeometry kPanelT5S3 = {960, 540, 120, 64800};

// The panel as one wire field: `name,width,height,rowBytes,assetBytes`.
//
// Two lines carry it and must stay one format, so one parser on the phone
// reads both (T-185): `INFO panel=<field>` from the map and tile sync
// consoles, and `ERR wrong panel <field>` from a refused wallet asset. The
// second one is the only answer the phone gets inside the wallet connection,
// because the wallet screen runs no `info` console (docs/sync-channel.md,
// "Where the channel lives").
//
// **The numbers are the answer; the name is a label.** The phone builds from
// the four numbers when it does not know the name, so a board whose geometry
// matches none of the rows below still answers usefully, as `other`. The name
// is looked up from the exact numbers and never from a model or a firmware
// version, both of which travel between boards by merge.
//
// Nothing else may join this field. It goes out on a channel anyone in radio
// range can read (the refusal is sealed only inside a paired session, the
// `info` reply is not sealed at all). Panel geometry is what a screenshot
// already shows; a board name, a document title or a count is not
// (CLAUDE.md in the parent repo, "Security").
inline const char* panelName(const PanelGeometry& p) {
  auto same = [&p](const PanelGeometry& k) {
    return p.width == k.width && p.height == k.height && p.rowBytes == k.rowBytes && p.bufferBytes == k.bufferBytes;
  };
  if (same(kPanelX4)) return "x4";
  if (same(kPanelX3)) return "x3";
  if (same(kPanelT5S3)) return "t5s3";
  return "other";
}

// Longest field: "other,65535,65535,65535,4294967295", 34 chars plus the NUL.
// The host test formats exactly that; it caught a first count of 30 here.
inline constexpr size_t kPanelFieldBufBytes = 40;

// False when the renderer answered zero for anything: a field of zeros would
// read as a real panel to a phone that trusts the numbers, and "has not said"
// (no field at all) is the honest answer then.
inline bool formatPanelField(const PanelGeometry& p, char* out, size_t outLen) {
  if (outLen == 0) return false;
  out[0] = '\0';
  if (p.width == 0 || p.height == 0 || p.rowBytes == 0 || p.bufferBytes == 0) return false;
  const int n = snprintf(out, outLen, "%s,%u,%u,%u,%lu", panelName(p), static_cast<unsigned>(p.width),
                         static_cast<unsigned>(p.height), static_cast<unsigned>(p.rowBytes),
                         static_cast<unsigned long>(p.bufferBytes));
  if (n <= 0 || static_cast<size_t>(n) >= outLen) {
    out[0] = '\0';
    return false;
  }
  return true;
}

// What the manifest's "panel" object declares. One asset set per wallet, and the
// wallet says which panel it was built for.
//
//   "panel": {"name":"x4","width":800,"height":480,"rowBytes":100,"assetBytes":48000}
//
// A manifest with no "panel" object predates that field. Treated as "the live
// panel", with the per-asset header check as the real gate -- see
// ../../../docs/wallet-viewer.md, "The manifest names the panel".
inline constexpr size_t kPanelNameBufBytes = 12;

struct DeclaredPanel {
  bool present = false;
  char name[kPanelNameBufBytes] = {0};
  uint16_t width = 0;
  uint16_t height = 0;
  uint16_t rowBytes = 0;
  uint32_t assetBytes = 0;
};

// A field the manifest left out (0) is not compared: it declared nothing about
// it. A field it did declare must match exactly.
inline bool panelMatches(const DeclaredPanel& declared, const PanelGeometry& live) {
  if (!declared.present) return true;
  if (declared.width != 0 && declared.width != live.width) return false;
  if (declared.height != 0 && declared.height != live.height) return false;
  if (declared.rowBytes != 0 && declared.rowBytes != live.rowBytes) return false;
  if (declared.assetBytes != 0 && declared.assetBytes != live.bufferBytes) return false;
  return true;
}

// One level's whole-page image, as the manifest describes it.
//
// The image is bigger than the panel and is not panel-shaped: the 1:1 page image
// is byte-identical on an X4 and an X3, because there is no grid in it and so
// nothing about it is cut to a screen. That is why a page image is validated
// against its own geometry (`rowBytes * nativeHeight == rawLen`) and against the
// panel window fitting inside it -- never against the panel's own width and
// height, which is what a tile asset is checked against.
struct PageImageSpec {
  bool present = false;
  char assetId[kAssetIdBufBytes] = {0};
  uint16_t nativeWidth = 0;
  uint16_t nativeHeight = 0;
  uint16_t rowBytes = 0;
  uint32_t rawLen = 0;
  // How far one press moves the window, in native pixels. The generator
  // guarantees windowStepX is a multiple of 8 -- see clampWindowOrigin().
  uint16_t windowStepX = 0;
  uint16_t windowStepY = 0;
  // Where the level opens. Not 0,0: on a 1:1 page that is the top-left margin.
  uint16_t focalX = 0;
  uint16_t focalY = 0;
};

// How far the window origin may travel on one axis: clamped, never wrapped.
// `span` is the image, `window` is the panel. A page smaller than the panel on an
// axis pins the origin at 0 rather than going negative.
inline uint32_t clampWindowOrigin(int32_t value, uint32_t span, uint32_t window) {
  if (span <= window) return 0;
  const int32_t limit = static_cast<int32_t>(span - window);
  if (value < 0) return 0;
  return value > limit ? static_cast<uint32_t>(limit) : static_cast<uint32_t>(value);
}

// The x limit in *bytes*, which is the constraint that actually matters: a row
// read starts at x/8 and runs for the panel's rowBytes, so it must not leave the
// image's row. Multiplying back by 8 makes the limit inherently 8-aligned, so
// clamping can never produce an unaligned origin even for an image whose
// nativeWidth is not a multiple of 8.
inline uint32_t maxWindowX(const PageImageSpec& page, uint16_t panelRowBytes) {
  if (page.rowBytes <= panelRowBytes) return 0;
  return static_cast<uint32_t>(page.rowBytes - panelRowBytes) * 8u;
}

// ---------------------------------------------------------------------------
// Machine-readable codes (P2)
//
// A boarding pass or a ticket is the most valuable thing a wallet can hold, and
// the only thing on this device that has to be read by a machine rather than by
// a person. So a code asset is not "a picture that happens to be a barcode":
//
//   * the laptop generator decodes the code, regenerates it clean, renders it to
//     the device asset and decodes it back OUT OF THAT ASSET. Only then does the
//     manifest say `verified` (tools/walletgen.py, verify_code_asset);
//   * the device checks the payload's sha256 before it draws it, which it does
//     for no other asset;
//   * nothing is drawn on top of it except the symbology label, and that only
//     where the framebuffer proves there is white space for it.
//
// The asset itself is an ordinary full-screen panel-native tile, so the read path
// is `Store::loadAssetIntoFrameBuffer()`'s, unchanged.
// ---------------------------------------------------------------------------

// "c001".
inline constexpr size_t kCodeIdBufBytes = 8;
// The longest symbology the generator emits is "datamatrix" (10 characters).
inline constexpr size_t kSymbologyBufBytes = 12;

// One entry of a page's `codes` array. Field names are the manifest's, verbatim.
//
// `payload` is deliberately **not** carried. The device has no use for the
// decoded text -- it draws the bitmap, it does not encode anything -- and a
// boarding-pass payload runs to hundreds of characters, which is a buffer nobody
// needs on a screen that must cost no RAM.
struct CodeEntry {
  bool present = false;
  char id[kCodeIdBufBytes] = {0};
  char symbology[kSymbologyBufBytes] = {0};
  char assetId[kAssetIdBufBytes] = {0};
  // Full sha256 of the payload, lowercase hex, from the manifest. Empty when the
  // manifest did not state one; then the header's 8-byte prefix is the authority
  // (WalletSha256.h, checkPayloadHash).
  char sha256[kSha256HexBufBytes] = {0};
  // The generator's round-trip result. **Defaults to false**: a manifest that
  // says nothing has not verified anything, and the safe reading of silence here
  // is "not verified", never "fine".
  bool verified = false;
  uint16_t moduleSize = 0;
  uint16_t quietZone = 0;
  // The code plus its quiet zone, in logical pixels. Read and logged; the label
  // placement does not trust them -- it reads the framebuffer instead, see
  // logicalBandIsBlank().
  uint16_t codeWidthPx = 0;
  uint16_t codeHeightPx = 0;
};

// Why an asset cannot be drawn, or Ok. The single gate every reader passes
// through -- the device (WalletStore::loadAssetIntoFrameBuffer), the host
// preview (test/wallet_preview) and the tests all call this one function, so a
// disagreement about the header layout cannot hide on one side.
enum class AssetCheck : uint8_t {
  Ok = 0,
  Malformed,          // bad magic, or fewer header bytes than the magic needs (32, or 48 for EWA2)
  Encrypted,          // flags bit 0 -- a later phase's job
  BitDepth,           // not 1 bpp
  WrongPanel,         // rawLen / width / height is not this panel's, or the window does not fit
  PageImageMismatch,  // a page image (1bpp or grey) whose header disagrees with the manifest
  NotACode,           // the manifest called it a code, the header says otherwise
  NotSealed,          // read off the card, but not EWA2: no sealer of this device wrote it (T-2103)
};

// Where the bytes being checked came from. It decides one thing: whether an
// EWA1 asset is acceptable at all.
//
// **On the card, only an asset this device sealed may be drawn** (T-2103,
// 2026-12-02). Every path that legitimately puts an asset on a card runs it
// through `AssetIngest`, which writes EWA2. An EWA1 there was therefore written
// past the sealer -- by `POST /upload`, WebDAV, a card reader, or a firmware
// older than T-2114 -- and there is nothing it can be decrypted with:
//
//   - **encrypted EWA1** is under a key this device does not hold (the phone's)
//     or under a keystream the T-2114 attack showed a sender can steer. Measured
//     2026-12-01 on an X3: the phone's own asset, copied over Wi-Fi, decrypted
//     under the device's key and drew a full page of noise with every check
//     passing (a page image is read a window at a time and its hash was never
//     checked).
//   - **clear EWA1** is a document nobody encrypted, which the panel would draw
//     as if it were the rider's -- the forged-bitmap case WalletAssetIngest.h
//     already closes for BLE.
//
// So the card rule is not "EWA1 for compatibility": it is "EWA2 or a refusal
// the rider can read". Nothing in the field depends on EWA1 being readable --
// manifest v2 is retired and every board re-syncs under T-2124.
//
// **GeneratorTree is the laptop's tree, not the card.** `tools/walletgen.py`
// writes EWA1 in the clear, and the host preview (test/wallet_preview) and the
// format tests read exactly that. They keep the default. A device reader passes
// `Card`, and only the device readers do.
enum class AssetSource : uint8_t { GeneratorTree, Card };

// The card rule above, as one predicate, so the readers, the header scan that
// counts what a card holds and the tests ask the same question.
inline bool assetMayRestOnCard(const AssetHeader& header) { return header.sealedByDevice(); }

// Shared head of both gates: the things that are wrong regardless of what shape
// the asset is meant to be.
//
// `allowEncrypted` is what the wallet key buys. Without a key an encrypted asset is
// refused, because drawing ciphertext puts noise on the panel and looks like a
// hardware fault; with one it is accepted here and decrypted after the read
// (WalletStore.cpp, `readWholeScreen`). The default is false so every caller that
// has no key -- the host preview, the tests -- keeps the P1 behaviour.
inline AssetCheck checkAssetCommon(const uint8_t* bytes, size_t len, AssetHeader& out, bool allowEncrypted = false,
                                   uint8_t wantBitDepth = kBitDepth1, AssetSource source = AssetSource::GeneratorTree) {
  if (!parseAssetHeader(bytes, len, out)) return AssetCheck::Malformed;
  // Before the key question, not after it: a locked rider shown "unlock first"
  // would unlock and still not get the page. Unlocking cannot fix this one.
  if (source == AssetSource::Card && !assetMayRestOnCard(out)) return AssetCheck::NotSealed;
  if (!allowEncrypted && (out.flags & kFlagEncrypted) != 0) return AssetCheck::Encrypted;
  // Exact, never "at least": a 1bpp reader handed 2bpp bytes would draw the page
  // at half width, and a grey reader handed 1bpp bytes would read the second and
  // third plane out of the next file's worth of nothing. Both are refusals.
  if (out.bitDepth != wantBitDepth) return AssetCheck::BitDepth;
  return AssetCheck::Ok;
}

// A page image: checked against its own stated geometry and against the panel
// window fitting inside it. Deliberately NOT against the panel's width and
// height -- see PageImageSpec.
inline AssetCheck checkPageImage(const uint8_t* bytes, size_t len, const PageImageSpec& page, const PanelGeometry& live,
                                 AssetHeader& out, bool allowEncrypted = false,
                                 AssetSource source = AssetSource::GeneratorTree) {
  const AssetCheck common = checkAssetCommon(bytes, len, out, allowEncrypted, kBitDepth1, source);
  if (common != AssetCheck::Ok) return common;
  if (out.assetType != AssetType::PageImage) return AssetCheck::PageImageMismatch;
  // The file must agree with what the manifest promised about it.
  if (out.width != page.nativeWidth || out.height != page.nativeHeight) return AssetCheck::PageImageMismatch;
  if (page.rowBytes == 0 || page.nativeHeight == 0) return AssetCheck::PageImageMismatch;
  if (static_cast<uint32_t>(page.rowBytes) * page.nativeHeight != page.rawLen) return AssetCheck::PageImageMismatch;
  if (out.rawLen != page.rawLen) return AssetCheck::PageImageMismatch;
  // And the window has to fit. A page image narrower or shorter than this panel
  // cannot fill it, and that is a wrong-device problem, not a corrupt file.
  if (page.rowBytes < live.rowBytes || page.nativeHeight < live.height) return AssetCheck::WrongPanel;
  return AssetCheck::Ok;
}

// --- Grey page images ------------------------------------------------------
//
// Same PageImageSpec, and the fields keep their meaning: `rowBytes` is the stride
// of ONE row of ONE plane (grey planes) or of one 2bpp row (grey image), and
// `rawLen` is the whole payload -- three planes for assetType 7, one image for
// assetType 6. So a grey planes asset is three times a 1bpp page and a grey image
// is twice it.

// Bytes of one plane, and where each plane starts inside the payload.
inline uint32_t greyPlaneBytes(const PageImageSpec& page) {
  return static_cast<uint32_t>(page.rowBytes) * page.nativeHeight;
}

inline uint32_t greyPlaneOffset(const PageImageSpec& page, const GreyPlane plane) {
  return greyPlaneBytes(page) * static_cast<uint32_t>(plane);
}

// Shared geometry checks for both grey forms: the header must agree with the
// manifest, the stride must be able to hold the width, and the panel window must
// fit inside the page. `payloadBytes` is what this form's rawLen has to be.
inline AssetCheck checkGreyGeometry(const AssetHeader& header, const PageImageSpec& page, const PanelGeometry& live,
                                    uint32_t payloadBytes, uint32_t pixelsPerByte) {
  if (header.width != page.nativeWidth || header.height != page.nativeHeight) return AssetCheck::PageImageMismatch;
  if (page.rowBytes == 0 || page.nativeHeight == 0 || page.nativeWidth == 0) return AssetCheck::PageImageMismatch;
  // A stride too narrow for the width cannot be right, and it is the one bug that
  // draws a *plausible* picture -- every row shifted a little further than the
  // last, which reads as a skewed document rather than as a broken file.
  if (static_cast<uint32_t>(page.rowBytes) * pixelsPerByte < page.nativeWidth) return AssetCheck::PageImageMismatch;
  if (payloadBytes != page.rawLen) return AssetCheck::PageImageMismatch;
  if (header.rawLen != page.rawLen) return AssetCheck::PageImageMismatch;
  // The window has to fit. Checked in the plane's own 1bpp stride, because that is
  // what a panel row is read out of, for the 2bpp form too: the device windows it
  // in plane bytes and reads two 2bpp bytes per plane byte (WalletGreyPage.cpp).
  // A grey image narrower than the panel is a wrong-device asset either way.
  const uint32_t planeRowBytes = pixelsPerByte == 8u ? page.rowBytes : greyPlaneRowBytes(page.nativeWidth);
  if (planeRowBytes < live.rowBytes || page.nativeHeight < live.height) return AssetCheck::WrongPanel;
  return AssetCheck::Ok;
}

// The baked planes the device draws.
inline AssetCheck checkGreyPlanes(const uint8_t* bytes, size_t len, const PageImageSpec& page,
                                  const PanelGeometry& live, AssetHeader& out, bool allowEncrypted = false,
                                  AssetSource source = AssetSource::GeneratorTree) {
  const AssetCheck common = checkAssetCommon(bytes, len, out, allowEncrypted, kBitDepth2, source);
  if (common != AssetCheck::Ok) return common;
  if (out.assetType != AssetType::GreyPlanes) return AssetCheck::PageImageMismatch;
  return checkGreyGeometry(out, page, live, greyPlaneBytes(page) * kGreyPlaneCount, 8u);
}

// The 2bpp form, which the viewer draws at DETAIL and 1:1 (T-196). Gated here
// rather than in the host tool so both forms are refused by the same file.
inline AssetCheck checkGreyImage(const uint8_t* bytes, size_t len, const PageImageSpec& page, const PanelGeometry& live,
                                 AssetHeader& out, bool allowEncrypted = false,
                                 AssetSource source = AssetSource::GeneratorTree) {
  const AssetCheck common = checkAssetCommon(bytes, len, out, allowEncrypted, kBitDepth2, source);
  if (common != AssetCheck::Ok) return common;
  if (out.assetType != AssetType::PageImageGrey) return AssetCheck::PageImageMismatch;
  // The format says a multiple of 8, same as the 1bpp page image (wallet-format.md
  // section 13). The reader relies on it: it windows in plane bytes of 8 pixels and
  // reads two 2bpp bytes per plane byte, so a width of 964 would let the view pan to
  // a last plane byte whose 2bpp bytes are not in the row -- OutOfRange, the level
  // marked failed, after every other pan had worked (review, 2026-12-01).
  if (page.nativeWidth % 8u != 0) return AssetCheck::PageImageMismatch;
  return checkGreyGeometry(out, page, live, static_cast<uint32_t>(page.rowBytes) * page.nativeHeight, 4u);
}

// A tile asset: exactly one panel frame, checked against the panel.
inline AssetCheck checkAssetForPanel(const uint8_t* bytes, size_t len, const PanelGeometry& live, AssetHeader& out,
                                     bool allowEncrypted = false, AssetSource source = AssetSource::GeneratorTree) {
  const AssetCheck common = checkAssetCommon(bytes, len, out, allowEncrypted, kBitDepth1, source);
  if (common != AssetCheck::Ok) return common;
  if (live.bufferBytes == 0 || out.rawLen != live.bufferBytes) return AssetCheck::WrongPanel;
  if (out.width != live.width || out.height != live.height) return AssetCheck::WrongPanel;
  return AssetCheck::Ok;
}

// A machine code: an ordinary panel-shaped tile that must also *say* it is a
// code. A manifest entry pointing at a document tile is a generator or a sync
// bug, and drawing page three of an insurance policy where a boarding pass
// should be is worse than drawing nothing.
inline AssetCheck checkCodeAsset(const uint8_t* bytes, size_t len, const PanelGeometry& live, AssetHeader& out,
                                 bool allowEncrypted = false, AssetSource source = AssetSource::GeneratorTree) {
  const AssetCheck panelCheck = checkAssetForPanel(bytes, len, live, out, allowEncrypted, source);
  if (panelCheck != AssetCheck::Ok) return panelCheck;
  if (out.assetType != AssetType::MachineCode) return AssetCheck::NotACode;
  return AssetCheck::Ok;
}

// The one decision that lets a code bitmap reach the panel.
//
// Pure, and called from exactly one place (WalletCodeActivity::showCurrent), so
// every branch is host-testable and no second path can grow beside it. The
// failure *screen* needs a renderer and cannot be tested on the host; this
// verdict, which is what selects it, can.
enum class CodeVerdict : uint8_t {
  Draw,            // refresh the panel
  RefuseAsset,     // the file, the gate or the hash said no -- nothing is drawn
  RefuseUnmarked,  // unverified, and the "not verified" marker had nowhere to go
};

// `loadedAndHashed` -- the payload is in the framebuffer and its sha256 matched.
// `manifestVerified` -- the manifest's `verified` for this code.
// `markerPlaced` -- the unverified marker was actually drawn on white space.
//
// An unverified code is shown, but only ever *marked* (docs/wallet-viewer.md,
// "Unverified codes are shown, marked"). So if the marker could not be placed,
// the code does not go up either: an unmarked unverified code is exactly the lie
// this feature must not tell.
inline CodeVerdict codeVerdict(bool loadedAndHashed, bool manifestVerified, bool markerPlaced) {
  if (!loadedAndHashed) return CodeVerdict::RefuseAsset;
  if (!manifestVerified && !markerPlaced) return CodeVerdict::RefuseUnmarked;
  return CodeVerdict::Draw;
}

// True when a horizontal band of the LOGICAL portrait screen holds no ink at all
// in a panel-native framebuffer.
//
// This is how the symbology label finds its space. The alternative was to trust
// `codeWidthPx` / `codeHeightPx` plus "the generator centres it" -- an assumption
// about a tool in another repo, guarding the one thing on this screen that must
// not be drawn over. Reading the bytes needs no assumption: if there is ink in
// the band, there is no label.
//
// Logical portrait (x, y) maps to panel (y, panelHeight - 1 - x)
// (GfxRenderer::rotateCoordinates(), lib/GfxRenderer/GfxRenderer.cpp:216-223), so
// a logical band of rows is a panel band of *columns* across every panel row --
// which is why this cannot be a memcmp over a row range.
inline bool logicalBandIsBlank(const uint8_t* fb, const PanelGeometry& panel, int y0, int y1) {
  if (fb == nullptr || panel.rowBytes == 0) return false;
  // A logical y is a panel x, so the band is clamped against the panel's WIDTH
  // (800), not its height. Getting this the wrong way round would check the wrong
  // 480 columns and pass a band that is not blank at all.
  if (y0 < 0) y0 = 0;
  if (y1 > static_cast<int>(panel.width)) y1 = panel.width;
  if (y1 <= y0) return false;
  for (uint16_t phyY = 0; phyY < panel.height; ++phyY) {
    const uint8_t* row = fb + static_cast<size_t>(phyY) * panel.rowBytes;
    for (int phyX = y0; phyX < y1; ++phyX) {
      // bit 1 = white; a cleared bit is ink (GfxRenderer.cpp:517-524).
      if (((row[phyX / 8] >> (7 - (phyX % 8))) & 1u) == 0u) return false;
    }
  }
  return true;
}

// Where LEFT/RIGHT land on the code ring.
//
// **The walk wraps; it does not clamp.** That is the opposite of the document
// viewer's arrows, on purpose: a page has edges because paper has edges, and a
// press at the edge doing nothing is what a sheet of paper does. A document's two
// or three codes have no edges and no spatial meaning -- a rider at a gate flips
// between a boarding pass and a bag tag and should not have to remember which end
// of the list they are at. A ring of two is also the common case, where clamping
// would make one of the two buttons dead half the time.
//
// One function, two call sites, so the browse screen's entry point is a step on
// the same ring rather than a second rule:
//
//   browse RIGHT -> walkCodeIndex(-1, +1, count) == 0            (the first code)
//   browse LEFT  -> walkCodeIndex(0,  -1, count) == count - 1    (the last)
//   code screen  -> walkCodeIndex(current, +/-1, count)
//
// Returns -1 for an item with no codes, which is the caller's cue to do nothing.
// A ring of one returns `from` unchanged, so the caller sees "no move" and spends
// no refresh.
inline int walkCodeIndex(int from, int delta, uint16_t count) {
  if (count == 0) return -1;
  const int n = static_cast<int>(count);
  int next = from + delta;
  // Modulo, written out: `%` on a negative left operand is implementation-defined
  // territory nobody should have to think about at a gate.
  while (next < 0) next += n;
  while (next >= n) next -= n;
  return next;
}

// Parses `CMD:GOTO_WALLET`'s optional arguments: nothing, an item index, or an
// item and a code index.
//
//   ""      -> item -1, code -1   (the browse list)
//   "0"     -> item  0, code -1   (open document 0)
//   "0 3"   -> item  0, code  3   (open document 0's code 3)
//
// False for anything else -- a negative number, a non-number, a third argument.
// Refused rather than coerced: a host script that mistypes an index should be told,
// not silently shown document 0 (../../../docs/wallet-viewer.md, "CMD:GOTO_WALLET").
//
// Range is NOT checked here; nothing outside the manifest knows how many documents
// a wallet has. WalletActivity checks it against the real list and says so on the
// panel and in the log.
inline bool parseGotoWalletArgs(const char* args, int& itemIndex, int& codeIndex) {
  itemIndex = -1;
  codeIndex = -1;
  if (args == nullptr) return true;

  int values[2] = {0, 0};
  int found = 0;
  size_t i = 0;
  for (;;) {
    while (args[i] == ' ' || args[i] == '\t') ++i;
    if (args[i] == '\0') break;
    if (args[i] < '0' || args[i] > '9') return false;  // no signs, no letters
    if (found >= 2) return false;                      // a third argument is a typo, not a feature
    int value = 0;
    while (args[i] >= '0' && args[i] <= '9') {
      value = value * 10 + (args[i] - '0');
      if (value > 9999) return false;  // no wallet has ten thousand documents
      ++i;
    }
    values[found++] = value;
  }
  if (found >= 1) itemIndex = values[0];
  if (found >= 2) codeIndex = values[1];
  return true;
}

// "qr" -> "QR", "pdf417" -> "PDF417". A symbology is a technical identifier, not
// prose: it is never translated, only upper-cased for the label. ASCII only,
// which is all a symbology name ever is.
//
// An empty or missing symbology becomes "CODE", so the label never comes out
// blank on a manifest that left the field out.
inline void symbologyLabel(const char* symbology, char* out, size_t outLen) {
  if (out == nullptr || outLen == 0) return;
  if (symbology == nullptr || symbology[0] == '\0') {
    const char* fallback = "CODE";
    size_t i = 0;
    for (; fallback[i] != '\0' && i + 1 < outLen; ++i) out[i] = fallback[i];
    out[i] = '\0';
    return;
  }
  size_t i = 0;
  for (; symbology[i] != '\0' && i + 1 < outLen; ++i) {
    const char c = symbology[i];
    out[i] = (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
  }
  out[i] = '\0';
}

// The level a manifest key names. "fit", "detail", "one_to_one" -- anything
// else is a level this firmware does not know and skips.
inline bool levelFromKey(const char* key, Level& out) {
  if (key == nullptr) return false;
  if (std::strcmp(key, "fit") == 0) {
    out = Level::Fit;
    return true;
  }
  if (std::strcmp(key, "detail") == 0) {
    out = Level::Detail;
    return true;
  }
  if (std::strcmp(key, "one_to_one") == 0) {
    out = Level::OneToOne;
    return true;
  }
  return false;
}

inline const char* levelName(Level level) {
  switch (level) {
    case Level::Fit:
      return "fit";
    case Level::Detail:
      return "detail";
    case Level::OneToOne:
      return "one_to_one";
  }
  return "?";
}

// CONFIRM cycles FIT -> DETAIL -> 1:1 -> FIT.
inline Level nextLevel(Level level) {
  switch (level) {
    case Level::Fit:
      return Level::Detail;
    case Level::Detail:
      return Level::OneToOne;
    case Level::OneToOne:
      return Level::Fit;
  }
  return Level::Fit;
}

}  // namespace wallet
