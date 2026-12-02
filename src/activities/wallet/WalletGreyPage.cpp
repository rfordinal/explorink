#include "WalletGreyPage.h"

#include <Arduino.h>
#include <GfxRenderer.h>
#include <GrayscaleFrame.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>

#include <cstring>

#include "WalletCryptoDevice.h"

namespace wallet {

namespace {

constexpr const char* kLogTag = "WALLETGREY";

// The same band height the firmware's own grey path uses, taken from it rather
// than repeated: 80 physical rows x 100 bytes = 8,000 bytes of scratch on the X4.
// The RLE sidecar's band size is the same number for the same reason (parent repo
// docs/wallet-format.md, section 7).
constexpr int kBandRows = GrayscaleFrame::STRIP_ROWS;
constexpr uint32_t kRawBandRows = 16;

}  // namespace

Error greyOutcomeToError(const GreyOutcome outcome) {
  switch (outcome) {
    case GreyOutcome::Ok:
      return Error::None;
    case GreyOutcome::Missing:
      return Error::NoAsset;
    case GreyOutcome::NotSealed:
      return Error::AssetNotSealed;
    case GreyOutcome::WrongPanel:
      return Error::AssetWrongSize;
    case GreyOutcome::Locked:
      return Error::Locked;
    case GreyOutcome::ShortRead:
      return Error::ShortRead;
    case GreyOutcome::DecryptFailed:
      return Error::AssetDecrypt;
    case GreyOutcome::NoFrameBuffer:
      return Error::NoFrameBuffer;
    case GreyOutcome::NoGreySupport:
    case GreyOutcome::NoScratch:
      // Never shown: the caller falls back to the 1bpp page, which is the same
      // document. Mapped to None so a screen that ignored that contract shows the
      // list's own state rather than a sentence about a panel feature.
      return Error::None;
    case GreyOutcome::NotOpen:
    case GreyOutcome::Unaligned:
    case GreyOutcome::OutOfRange:
    case GreyOutcome::BadAsset:
      return Error::BadAsset;
  }
  return Error::BadAsset;
}

GreyOutcome GreyPageReader::open(const PageImageSpec& page, const GfxRenderer& renderer, const GreyForm form) {
  if (!page.present || !isValidAssetId(page.assetId)) return GreyOutcome::BadAsset;
  // Already the right file: an A/B toggle or a pan must not pay for an open.
  if (open_ && form_ == form && std::strcmp(spec_.assetId, page.assetId) == 0) return GreyOutcome::Ok;
  close();

  char path[kAssetPathBufBytes];
  if (!buildAssetPath(page.assetId, path, sizeof(path))) return GreyOutcome::BadAsset;
  if (!Storage.openFileForRead(kLogTag, path, file_)) {
    LOG_ERR(kLogTag, "no grey plane asset %s", path);
    return GreyOutcome::Missing;
  }

  uint8_t raw[kAssetHeaderMaxBytes];
  size_t rawLen = 0;
  if (!readAssetHeaderBytes(file_, raw, rawLen)) {
    LOG_ERR(kLogTag, "grey header short or neither EWA1 nor EWA2: %s", path);
    file_.close();
    return GreyOutcome::BadAsset;
  }

  const PanelGeometry live = livePanel(renderer);
  // A key in hand is what lets an encrypted asset through the gate. Exactly the
  // same rule as every other asset: grey is not a second crypto path, it is more
  // rows of the same one (docs/wallet-crypto.md).
  const bool haveKey = Session::instance().hasKey();
  const AssetCheck check = form == GreyForm::Image
                               ? checkGreyImage(raw, rawLen, page, live, header_, haveKey, AssetSource::Card)
                               : checkGreyPlanes(raw, rawLen, page, live, header_, haveKey, AssetSource::Card);
  if (check != AssetCheck::Ok) {
    LOG_ERR(kLogTag, "grey asset %s refused: type %u depth %u %ux%u rawLen %lu vs manifest %ux%u/%u B row, rawLen %lu",
            path, static_cast<unsigned>(header_.assetType), static_cast<unsigned>(header_.bitDepth),
            static_cast<unsigned>(header_.width), static_cast<unsigned>(header_.height),
            static_cast<unsigned long>(header_.rawLen), static_cast<unsigned>(page.nativeWidth),
            static_cast<unsigned>(page.nativeHeight), static_cast<unsigned>(page.rowBytes),
            static_cast<unsigned long>(page.rawLen));
    file_.close();
    switch (check) {
      case AssetCheck::Encrypted:
        return GreyOutcome::Locked;
      case AssetCheck::NotSealed:
        return GreyOutcome::NotSealed;
      case AssetCheck::WrongPanel:
        return GreyOutcome::WrongPanel;
      default:
        return GreyOutcome::BadAsset;
    }
  }

  encrypted_ = (header_.flags & kFlagEncrypted) != 0;
  if (encrypted_ && !buildAssetIvForAsset(header_, page.assetId, iv_)) {
    LOG_ERR(kLogTag, "grey asset %s has no usable IV", page.assetId);
    file_.close();
    return GreyOutcome::BadAsset;
  }
  // The whole payload once, before any plane reaches the panel -- grey is more
  // rows of the 1bpp path, and so is the reason it needs this (WalletStore.h,
  // verifyPagePayload).
  {
    Error verifyError = Error::None;
    if (!verifyPagePayload(file_, header_, encrypted_, iv_, verifyError)) {
      file_.close();
      secureWipe(iv_, sizeof(iv_));
      encrypted_ = false;
      switch (verifyError) {
        case Error::Locked:
          return GreyOutcome::Locked;
        case Error::ShortRead:
          return GreyOutcome::ShortRead;
        case Error::NoFrameBuffer:
          // No heap for the check: a capability answer, so the viewer falls back
          // to the 1bpp page, which runs the same check on its own file.
          return GreyOutcome::NoScratch;
        default:
          return GreyOutcome::DecryptFailed;
      }
    }
  }
  form_ = form;
  srcRowBytes_ = page.rowBytes;
  spec_ = page;
  if (form == GreyForm::Image) {
    // The plane geometry the rest of this file and the viewer work in.
    spec_.rowBytes = static_cast<uint16_t>(greyPlaneRowBytes(page.nativeWidth));
    // 16 rows, not the 80-row plane band: readPlaneWindow() reads one row at a
    // time anyway, so a taller band buys no speed and costs heap. At 80 rows the
    // X3 (C3) dropped to 28.5 KB free and a 16 KB largest block while a grey page
    // was open (measured 2026-12-01); 16 rows is 3.2 KB there.
    rawRows_ = kRawBandRows;
    rawPlaneRowBytes_ = live.rowBytes;
    raw_ = makeUniqueNoThrow<uint8_t[]>(static_cast<size_t>(live.rowBytes) * 2u * rawRows_);
    if (!raw_) {
      LOG_ERR(kLogTag, "OOM: %u bytes for the 2bpp band", static_cast<unsigned>(live.rowBytes * 2u * rawRows_));
      file_.close();
      return GreyOutcome::NoScratch;
    }
  }
  open_ = true;
  // B/row is the file's own stride (2bpp for the image form); B/plane is one 1bpp
  // plane in the stride this reader windows in -- the earlier line printed the 2bpp
  // stride times the height as a plane, twice the real size (review, 2026-12-01).
  LOG_INF(kLogTag, "grey %s open: %s %ux%u, %u B/row, %lu B/plane, step %u,%u%s",
          form == GreyForm::Image ? "page (2bpp)" : "planes", page.assetId, static_cast<unsigned>(page.nativeWidth),
          static_cast<unsigned>(page.nativeHeight), static_cast<unsigned>(srcRowBytes_),
          static_cast<unsigned long>(spec_.rowBytes) * spec_.nativeHeight, static_cast<unsigned>(page.windowStepX),
          static_cast<unsigned>(page.windowStepY), encrypted_ ? ", encrypted" : "");
  return GreyOutcome::Ok;
}

void GreyPageReader::close() {
  // Before the file goes: a producer that cannot read is worse than no producer.
  releaseReplaySource();
  if (open_ || file_.isOpen()) file_.close();
  open_ = false;
  spec_ = PageImageSpec{};
  header_ = AssetHeader{};
  encrypted_ = false;
  secureWipe(iv_, sizeof(iv_));
  raw_.reset();
  rawRows_ = 0;
  rawPlaneRowBytes_ = 0;
  srcRowBytes_ = 0;
  form_ = GreyForm::Planes;
}

void GreyPageReader::releaseReplaySource() {
  GrayscaleFrame::clearPlaneSource(this);
  replayArmed_ = false;
}

bool GreyPageReader::planeBandThunk(void* const ctx, const bool lsbPlane, uint8_t* const rows, const int yStart,
                                    const int numRows) {
  return static_cast<GreyPageReader*>(ctx)->fillPlaneBand(lsbPlane, rows, yStart, numRows);
}

bool GreyPageReader::fillPlaneBand(const bool lsbPlane, uint8_t* const rows, const int yStart, const int numRows) {
  if (!open_ || !replayArmed_ || rows == nullptr || numRows <= 0 || yStart < 0) return false;
  const uint32_t y = replayY_ + static_cast<uint32_t>(yStart);
  if (y + static_cast<uint32_t>(numRows) > spec_.nativeHeight) return false;
  // The same call the panel path makes, with the same window and the same stride.
  // That is the whole argument for a producer over a buffer: there is no second
  // implementation to drift.
  const GreyOutcome outcome = readPlaneRows(lsbPlane ? GreyPlane::Lsb : GreyPlane::Msb, replayXByte_, y,
                                            static_cast<uint32_t>(numRows), rows, replayRowBytes_);
  if (outcome != GreyOutcome::Ok) {
    LOG_ERR(kLogTag, "grey capture band y=%lu refused: %s", static_cast<unsigned long>(y), greyOutcomeName(outcome));
    return false;
  }
  return true;
}

GreyOutcome GreyPageReader::readPlaneRows(const GreyPlane plane, const uint32_t xByte, const uint32_t y,
                                          const uint32_t rows, uint8_t* const dest, const uint32_t destRowBytes) {
  // A hint; the key is borrowed per row inside readPlaneWindow(), after each
  // row's card read (WalletStore.h). A wallet locked between rows ends the page.
  if (encrypted_ && !Session::instance().hasKey()) return GreyOutcome::Locked;
  Error error = Error::None;
  if (form_ == GreyForm::Image) {
    // Two 2bpp bytes per plane byte: the window starts at 2 * xByte in the file's
    // own stride and is 2 * destRowBytes wide. Read a band, unpack each row into
    // the plane asked for, next band. The same rows are read once per plane --
    // three passes a screen, the price WalletPipeline.kt names for this form.
    if (!raw_ || destRowBytes > rawPlaneRowBytes_) return GreyOutcome::NoScratch;
    if ((xByte + destRowBytes) * 2u > srcRowBytes_) return GreyOutcome::OutOfRange;
    for (uint32_t done = 0; done < rows;) {
      const uint32_t n = rows - done < rawRows_ ? rows - done : rawRows_;
      if (!readPlaneWindow(file_, encrypted_, iv_, static_cast<uint32_t>(header_.payloadOffset()), 0, srcRowBytes_,
                           xByte * 2u, y + done, n, raw_.get(), destRowBytes * 2u, error)) {
        if (error == Error::Locked) return GreyOutcome::Locked;
        return error == Error::AssetDecrypt ? GreyOutcome::DecryptFailed : GreyOutcome::ShortRead;
      }
      for (uint32_t r = 0; r < n; ++r) {
        greyImageRowToPlane(raw_.get() + r * destRowBytes * 2u, dest + (done + r) * destRowBytes, destRowBytes, plane);
      }
      done += n;
    }
    return GreyOutcome::Ok;
  }
  if (!readPlaneWindow(file_, encrypted_, iv_, static_cast<uint32_t>(header_.payloadOffset()),
                       greyPlaneOffset(spec_, plane), spec_.rowBytes, xByte, y, rows, dest, destRowBytes, error)) {
    if (error == Error::Locked) return GreyOutcome::Locked;
    return error == Error::AssetDecrypt ? GreyOutcome::DecryptFailed : GreyOutcome::ShortRead;
  }
  return GreyOutcome::Ok;
}

GreyOutcome GreyPageReader::readImageAllPlanes(const uint32_t xByte, const uint32_t y, const uint32_t rows,
                                               uint8_t* const base, uint8_t* const lsb, uint8_t* const msb,
                                               const uint32_t destRowBytes) {
  if (encrypted_ && !Session::instance().hasKey()) return GreyOutcome::Locked;
  if (!raw_ || destRowBytes > rawPlaneRowBytes_) return GreyOutcome::NoScratch;
  if ((xByte + destRowBytes) * 2u > srcRowBytes_) return GreyOutcome::OutOfRange;
  Error error = Error::None;
  for (uint32_t done = 0; done < rows;) {
    const uint32_t n = rows - done < rawRows_ ? rows - done : rawRows_;
    if (!readPlaneWindow(file_, encrypted_, iv_, static_cast<uint32_t>(header_.payloadOffset()), 0, srcRowBytes_,
                         xByte * 2u, y + done, n, raw_.get(), destRowBytes * 2u, error)) {
      if (error == Error::Locked) return GreyOutcome::Locked;
      return error == Error::AssetDecrypt ? GreyOutcome::DecryptFailed : GreyOutcome::ShortRead;
    }
    for (uint32_t r = 0; r < n; ++r) {
      const uint8_t* const src = raw_.get() + r * destRowBytes * 2u;
      const size_t at = static_cast<size_t>(done + r) * destRowBytes;
      greyImageRowToPlane(src, base + at, destRowBytes, GreyPlane::Base);
      greyImageRowToPlane(src, lsb + at, destRowBytes, GreyPlane::Lsb);
      greyImageRowToPlane(src, msb + at, destRowBytes, GreyPlane::Msb);
    }
    done += n;
  }
  return GreyOutcome::Ok;
}

GreyOutcome GreyPageReader::render(const uint32_t x, const uint32_t y, GfxRenderer& renderer,
                                   const HalDisplay::RefreshMode baseMode, GreyTimings& timings) {
  timings = GreyTimings{};
  // A new frame starts: whatever window the capture path was armed for is history
  // from here on, whether this attempt succeeds or not.
  releaseReplaySource();
  if (!open_) return GreyOutcome::NotOpen;
  if (!renderer.hasFrameBuffer()) return GreyOutcome::NoFrameBuffer;
  // Asked before anything is drawn, because the answer decides whether the caller
  // draws the 1bpp page instead. Drawing the base frame on a panel that cannot
  // nudge would put a page on the glass where every grey reads BLACK -- grey
  // shares the base frame's ink (docs/eink-grayscale.md).
  if (!renderer.supportsStripGrayscale()) return GreyOutcome::NoGreySupport;
  if ((x % 8) != 0) {
    LOG_ERR(kLogTag, "window x=%lu is not 8-aligned", static_cast<unsigned long>(x));
    return GreyOutcome::Unaligned;
  }

  const uint32_t rowBytes = renderer.getDisplayWidthBytes();
  const uint32_t rows = renderer.getDisplayHeight();
  const uint32_t xByte = x / 8;
  if (xByte + rowBytes > spec_.rowBytes || y + rows > spec_.nativeHeight) {
    LOG_ERR(kLogTag, "grey window %lu,%lu does not fit %ux%u", static_cast<unsigned long>(x),
            static_cast<unsigned long>(y), static_cast<unsigned>(spec_.nativeWidth),
            static_cast<unsigned>(spec_.nativeHeight));
    return GreyOutcome::OutOfRange;
  }

  // 8 KB, and it must exist before the base frame goes up: a base frame with no
  // planes behind it is a page whose greys are black, which is worse than the 1bpp
  // page the caller would otherwise draw. So the allocation is the first thing that
  // can fail and the last thing before the panel is touched.
  const size_t scratchBytes = static_cast<size_t>(rowBytes) * kBandRows;
  auto scratch = makeUniqueNoThrow<uint8_t[]>(scratchBytes);
  if (!scratch) {
    LOG_ERR(kLogTag, "OOM: %u bytes for the grey plane band", static_cast<unsigned>(scratchBytes));
    return GreyOutcome::NoScratch;
  }

  const uint32_t tStart = micros();

  // The 2bpp page, read once: when there is room, the base pass also unpacks both
  // planes into RAM, so the plane pass below streams from memory instead of
  // reading the same window off the card twice more. Measured on board B
  // (T5 S3 Pro, 960x540), 2026-12-01: three reads cost 1.20 + 2.41 s of card and a
  // grey pan took 6.35 s. 2 x one plane is 129.6 KB there -- PSRAM on an S3. On a
  // C3 the allocation fails and the three-pass read stays, slower but the same
  // picture.
  std::unique_ptr<uint8_t[]> planeCache;
  if (form_ == GreyForm::Image) {
    planeCache = makeUniqueNoThrow<uint8_t[]>(static_cast<size_t>(rowBytes) * rows * 2u);
    if (!planeCache) LOG_INF(kLogTag, "no room for the plane cache: reading the 2bpp window three times");
  }
  uint8_t* const lsbCache = planeCache ? planeCache.get() : nullptr;
  uint8_t* const msbCache = planeCache ? planeCache.get() + static_cast<size_t>(rowBytes) * rows : nullptr;

  // 1. The base plane, straight into the framebuffer. Same window, same row maths
  // as the 1bpp page -- it *is* a 1bpp page, the one where black and both greys
  // are ink.
  const GreyOutcome base =
      planeCache ? readImageAllPlanes(xByte, y, rows, renderer.getFrameBuffer(), lsbCache, msbCache, rowBytes)
                 : readPlaneRows(GreyPlane::Base, xByte, y, rows, renderer.getFrameBuffer(), rowBytes);
  timings.baseCardUs = micros() - tStart;
  // Bytes off the card, not bytes into the panel: the 2bpp form reads two source
  // bytes per plane byte, and with the cache this pass is the only card read.
  const uint32_t srcPerPlaneByte = form_ == GreyForm::Image ? 2u : 1u;
  if (base == GreyOutcome::Ok) timings.cardBytes += rowBytes * rows * srcPerPlaneByte;
  if (base != GreyOutcome::Ok) {
    // Nothing has been written to the controller yet, and the framebuffer holds a
    // half-read frame the caller is about to replace (the viewer draws the same
    // page in 1bpp).
    return base;
  }

  const uint32_t tBaseRead = micros();
  renderer.displayGrayscaleBase(baseMode);
  const uint32_t tBaseShown = micros();
  timings.baseDisplayUs = tBaseShown - tBaseRead;

  // No-op on the X4, a real OEM settle on the X3 (PanelDriver.h:117-119).
  renderer.preconditionGrayscale();
  // The strip writes below talk to the controller directly, so nothing may be in
  // flight. GrayscaleFrame::writePlanes does the same, for the same reason.
  renderer.waitRefreshComplete();

  // 2. Both planes, band by band, card straight to controller RAM. This is the
  // whole reason the generator bakes them: there is no picture to draw here, only
  // 8,000 bytes to move twelve times.
  GreyOutcome planes = GreyOutcome::Ok;
  for (uint8_t p = 0; p < 2 && planes == GreyOutcome::Ok; ++p) {
    const GreyPlane plane = p == 0 ? GreyPlane::Lsb : GreyPlane::Msb;
    for (uint32_t band = 0; band < rows; band += kBandRows) {
      const uint32_t bandRows = (rows - band < static_cast<uint32_t>(kBandRows)) ? rows - band : kBandRows;
      const uint32_t tRead = micros();
      if (planeCache) {
        const uint8_t* const cache = plane == GreyPlane::Lsb ? lsbCache : msbCache;
        std::memcpy(scratch.get(), cache + static_cast<size_t>(band) * rowBytes,
                    static_cast<size_t>(bandRows) * rowBytes);
      } else {
        planes = readPlaneRows(plane, xByte, y + band, bandRows, scratch.get(), rowBytes);
      }
      const uint32_t tWrite = micros();
      // With the cache this is a memcpy: its time still lands here (it is the
      // fetch step of the band), but no card bytes do.
      timings.planeCardUs += tWrite - tRead;
      if (planes != GreyOutcome::Ok) break;
      if (!planeCache) timings.cardBytes += rowBytes * bandRows * srcPerPlaneByte;
      renderer.writeGrayscalePlaneStrip(plane == GreyPlane::Lsb, scratch.get(), static_cast<int>(band),
                                        static_cast<int>(bandRows));
      timings.planeWriteUs += micros() - tWrite;
    }
  }

  if (planes != GreyOutcome::Ok) {
    // Plane bits are in controller RAM and the base frame is on the glass. The
    // cleanup is not optional even here -- especially here: BW RAM holds plane bits
    // now, and the next refresh would diff them against the frame and drive nearly
    // every pixel (measured 2026-08-05, docs/eink-grayscale.md, "The window is the
    // diff"). No nudge is fired, so the panel keeps the base frame, where grey
    // reads black; the caller replaces it (the viewer draws the same page in 1bpp).
    const uint32_t tCleanup = micros();
    renderer.cleanupGrayscaleWithFrameBuffer();
    renderer.resyncControllerBwRam();
    timings.cleanupUs = micros() - tCleanup;
    timings.totalUs = micros() - tStart;
    return planes;
  }

  // 3. The nudge. Short waveform: three active frame groups against the HALF
  // base's dozens (Ssd1677Luts.h:24-26).
  const uint32_t tPlanesDone = micros();
  renderer.displayGrayBuffer();
  const uint32_t tGrey = micros();
  timings.nudgeUs = tGrey - tPlanesDone;

  // 4. The cleanup, which is not optional and is not the caller's business.
  renderer.cleanupGrayscaleWithFrameBuffer();
  renderer.resyncControllerBwRam();
  timings.cleanupUs = micros() - tGrey;

  timings.totalUs = micros() - tStart;

  // The panel now carries these exact plane bytes, and nothing kept them: the band
  // scratch is about to be freed. Arm the capture path to read them again on demand
  // so CMD:SCREENSHOT_GRAY can answer for a wallet page at all (docs/wallet-grey.md,
  // "What a host can see of a grey frame"). Eight bytes of registration, not a
  // 96,000 byte shadow.
  replayXByte_ = xByte;
  replayY_ = y;
  replayRowBytes_ = rowBytes;
  replayArmed_ = true;
  GrayscaleFrame::setPlaneSource(GrayPlaneSource{this, &GreyPageReader::planeBandThunk});
  return GreyOutcome::Ok;
}

// --- The A/B switch --------------------------------------------------------

namespace grey {

namespace {

bool enabled_ = false;
HalDisplay::RefreshMode baseMode_ = HalDisplay::HALF_REFRESH;
GreyLedger ledger_;
uint32_t lastOneBppCardUs_ = 0;
uint32_t lastOneBppRefreshUs_ = 0;
uint32_t lastOneBppCardBytes_ = 0;

}  // namespace

bool enabled() { return enabled_; }

void setEnabled(const bool on) {
  if (enabled_ != on) ledger_.requestRepaint();
  enabled_ = on;
}

bool toggle() {
  setEnabled(!enabled_);
  return enabled_;
}

HalDisplay::RefreshMode baseMode() { return baseMode_; }

void setBaseMode(const HalDisplay::RefreshMode mode) {
  if (baseMode_ != mode) ledger_.requestRepaint();
  baseMode_ = mode;
}

const char* baseModeName() { return baseMode_ == HalDisplay::FAST_REFRESH ? "fast" : "half"; }

bool consumeRepaintRequest() { return ledger_.consumeRepaint(); }

void noteGreyAttempt(const GreyOutcome outcome, const GreyTimings& timings) { ledger_.noteAttempt(outcome, timings); }

void noteBwFrame() { ledger_.noteBwFrame(); }

const GreyLedger& status() { return ledger_; }

void recordOneBpp(const uint32_t cardUs, const uint32_t refreshUs, const uint32_t cardBytes) {
  lastOneBppCardUs_ = cardUs;
  lastOneBppRefreshUs_ = refreshUs;
  lastOneBppCardBytes_ = cardBytes;
}

uint32_t lastOneBppCardUs() { return lastOneBppCardUs_; }
uint32_t lastOneBppRefreshUs() { return lastOneBppRefreshUs_; }
uint32_t lastOneBppCardBytes() { return lastOneBppCardBytes_; }

}  // namespace grey

}  // namespace wallet
