#pragma once

// The one seam between the firmware's GNSS receiver and anything that wants a
// position from it. There is no interface and no base class here on purpose:
// MapActivity::applyFix() is already the transport-agnostic funnel every
// position source ends in (BLE, the serial console, and now this), so a source
// only needs to be able to reach the driver and to turn it on.
//
// Gated on FREEINK_CAP_GNSS: "this build has a receiver". Set in env:t5s3pro
// and env:gh_release_t5s3pro, because no other board here has one.
//
// Two flags, not one, since 0.3.0. Until then the receiver sat behind
// ENABLE_GNSS_CMD, the bring-up console's flag, so a release env could have
// the receiver only by also shipping CMD:GNSS, whose reply is the rider's
// exact position (parent docs/TODO.md, T-2091). ENABLE_GNSS_CMD now gates the
// bench half alone: CMD:GNSS and the synthetic sky (GnssFakeSky.h). The track
// log (GnssLog.h) is the rider's and rides on this flag. It implies this flag;
// the #error below holds that.

#if defined(ENABLE_GNSS_CMD) && !defined(FREEINK_CAP_GNSS)
#error "ENABLE_GNSS_CMD is the console for a receiver: set FREEINK_CAP_GNSS too"
#endif

#ifdef FREEINK_CAP_GNSS

#include <Gnss.h>

// The single receiver instance, defined in main.cpp. main.cpp's loop() is what
// calls poll() on it, every iteration; a reader here only ever reads fix().
extern Gnss gnss;

// Powers the receiver's rail and opens the UART with this board's pins, baud
// and RX ring. Returns false when the rail or the I2C expander behind it did
// not answer, and true when the receiver is already running -- Gnss::begin()
// treats a second call as a no-op, deliberately, so a caller that cannot know
// who else started it can just ask.
//
// The rail is shared with the LoRa radio and the enable behind it is a PCA9535
// pin; both of those live in main.cpp's gnssPowerEnable(), which is where the
// board knowledge belongs. Nothing above this line has to know about either.
bool gnssStart();

#endif  // FREEINK_CAP_GNSS
