"""
PlatformIO pre-build script: make Panel_EPD's scan cost scale with what changed
(T5 S3 Pro partial refresh). docs/t5s3-partial-refresh.md, section 9.

Why: every pass clocks all 540 rows, and each row is one esp_lcd transaction,
an end-of-transfer ISR and a yield -- about 80 us a row against 15 us of data
at 16 MHz. A marker window cost 43 ms a pass even with nothing to read
(measured on board B, 2026-12-14). Two edits:

1. Panel_EPD::task_update tracks the rows it armed since the panel last went
   idle and runs blit_dmabuf only inside that range. Outside it a row is all
   no-op, which is what blit_dmabuf would have produced.
2. Bus_EPD::skipScanLine advances the gate with a bare LE/CKV pulse. Used only
   when the previous row sent zeros, so the source shift register already
   holds the no-op line it would have been sent again. epdiy's I2S path does
   the same (render_i2s.c).

Every gate row still gets its CKV pulse; only the data transfer is skipped.
It also exports the last finished frame's passes, rows blitted and scan time,
so the saving is measured on the board rather than argued, and a runtime
switch, lgfx::epd_scan_scope, turns both edits off for an A/B on one binary
(CMD:EPDWIN in a devel build).

Idempotent by a versioned marker; aborts the build if an anchor is missing,
because a half-patched Panel_EPD.cpp is worse than an unpatched one.
"""

from pathlib import Path

Import("env")  # noqa: F821 (SCons-injected global)

PROJECT_DIR = Path(env.subst("$PROJECT_DIR"))  # noqa: F821
# Bump the suffix whenever the edits change. A tree patched by an older
# version carries the bare prefix, and the script refuses it instead of
# stacking new edits on old ones: delete .pio/libdeps/<env>/M5GFX and rebuild,
# PlatformIO reinstalls it pristine.
MARKER_PREFIX = "EXPLORINK_SCAN_SCOPE"
MARKER = MARKER_PREFIX + "_V2"

HPP_EDITS = [
    (
        "  struct Panel_EPD : public Panel_HasBuffer\n  {",
        "  // " + MARKER + ": see scripts/patch_m5gfx.py in the firmware repo.\n"
        "  extern volatile bool epd_scan_scope;\n"
        "  extern volatile uint32_t epd_last_passes;\n"
        "  extern volatile uint32_t epd_last_blit_rows;\n"
        "  extern volatile uint32_t epd_last_scan_us;\n"
        "  extern volatile uint32_t epd_frames;\n"
        "\n"
        "  struct Panel_EPD : public Panel_HasBuffer\n  {",
        1,
    ),
]

BUS_HPP_EDITS = [
    (
        "  void writeScanLine(const uint8_t *data, uint32_t length);\n",
        "  void writeScanLine(const uint8_t *data, uint32_t length);\n"
        "  // " + MARKER + ": advance the gate one row without a transfer.\n"
        "  void skipScanLine(void);\n",
        1,
    ),
]

# A skipped row is the same LE/CKV sequence a transfer makes (writeScanLine
# raises CKV and drops LE, notify_line_done drops CKV and raises LE), minus the
# data. The source shift register keeps what the last transfer left in it, so
# this is only equivalent to sending a zero line when that last transfer WAS a
# zero line -- Panel_EPD guarantees it by sending the first out-of-range row of
# each run for real. CKV high for 2 us: a zero row drives nothing, so its gate
# time does not matter, and 2 us stays inside the 200 kHz CKV ceiling epdiy
# cites for this panel family (render_i2s.c). Same move epdiy's I2S path makes.
BUS_CPP_EDITS = [
    (
        "bool Bus_EPD::init(void)\n{",
        "// " + MARKER + "\n"
        "void Bus_EPD::skipScanLine(void)\n"
        "{\n"
        "  while (_bus_busy) { taskYIELD(); }\n"
        "  lgfx::gpio_lo(_config.pin_le);\n"
        "  lgfx::gpio_hi(_config.pin_ckv);\n"
        "  lgfx::delayMicroseconds(2);\n"
        "  lgfx::gpio_lo(_config.pin_ckv);\n"
        "  lgfx::gpio_hi(_config.pin_le);\n"
        "  lgfx::delayMicroseconds(1);\n"
        "}\n"
        "\n"
        "bool Bus_EPD::init(void)\n{",
        1,
    ),
]

CPP_EDITS = [
    # Globals, ahead of task_update and still inside lgfx::v1.
    (
        "  void Panel_EPD::task_update(Panel_EPD* me)\n  {",
        "  // " + MARKER + "\n"
        "  volatile bool epd_scan_scope = true;\n"
        "  volatile uint32_t epd_last_passes = 0;\n"
        "  volatile uint32_t epd_last_blit_rows = 0;\n"
        "  volatile uint32_t epd_last_scan_us = 0;\n"
        "  volatile uint32_t epd_frames = 0;\n"
        "\n"
        "  void Panel_EPD::task_update(Panel_EPD* me)\n  {",
        1,
    ),
    # State. The range starts as the whole panel: nothing is known about the
    # step framebuffer until the first pass that ends with nothing in flight.
    (
        "    bool remain = false;\n",
        "    bool remain = false;\n"
        "    // " + MARKER + ": rows that may hold a pixel mid-waveform.\n"
        "    int32_t act_top = 0;\n"
        "    int32_t act_bot = (int32_t)mh - 1;\n"
        "    uint32_t frame_passes = 0, frame_blit_rows = 0, frame_start_us = 0;\n",
        1,
    ),
    # Every arming site sets row_armed. Three loops (fast, text, quality),
    # each with the same two assignments.
    ("d[1] = s0;", "d[1] = s0; row_armed = true;", 3),
    ("d[3] = s1;", "d[3] = s1; row_armed = true;", 3),
    (
        "          do {\n            size_t w = new_data.w >> 1;",
        "          do {\n            bool row_armed = false;\n            size_t w = new_data.w >> 1;",
        1,
    ),
    (
        "          } while (--h);",
        "            if (row_armed) {\n"
        "              const int32_t ry = (int32_t)new_data.y + (int32_t)(new_data.h - h);\n"
        "              if (ry < act_top) act_top = ry;\n"
        "              if (ry > act_bot) act_bot = ry;\n"
        "            }\n"
        "          } while (--h);",
        1,
    ),
    # The scan: same rows clocked, blit only inside the active range.
    (
        "      int w = (memory_w + 15) >> 4;\n      remain = false;\n",
        "      int w = (memory_w + 15) >> 4;\n      remain = false;\n"
        "      const bool scope = epd_scan_scope && magni_h == 1;\n"
        "      bool latched_zero = false;\n"
        "      if (frame_passes == 0) frame_start_us = lgfx::micros();\n"
        "      ++frame_passes;\n",
        1,
    ),
    (
        "        if (blit_dmabuf(dma_buf, &me->_step_framebuf[(y * memory_w >> 1) * 2], me->_lut_2pixel, w)) {\n"
        "          remain = true;\n"
        "        }\n",
        "        if (!scope || ((int32_t)y >= act_top && (int32_t)y <= act_bot)) {\n"
        "          ++frame_blit_rows;\n"
        "          latched_zero = false;\n"
        "          if (blit_dmabuf(dma_buf, &me->_step_framebuf[(y * memory_w >> 1) * 2], me->_lut_2pixel, w)) {\n"
        "            remain = true;\n"
        "          }\n"
        "        } else if (latched_zero) {\n"
        "          bus->scanlineDone();\n"
        "          bus->skipScanLine();\n"
        "          continue;\n"
        "        } else {\n"
        "          memset(dma_buf, 0, w * sizeof(uint32_t));\n"
        "          latched_zero = true;\n"
        "        }\n",
        1,
    ),
    (
        "      if (remain == false) {\n        bus->powerControl(false);\n      }\n",
        "      if (remain == false) {\n        bus->powerControl(false);\n"
        "        epd_last_passes = frame_passes;\n"
        "        epd_last_blit_rows = frame_blit_rows;\n"
        "        epd_last_scan_us = lgfx::micros() - frame_start_us;\n"
        "        epd_frames = epd_frames + 1;\n"
        "        frame_passes = 0;\n"
        "        frame_blit_rows = 0;\n"
        "        act_top = (int32_t)mh;\n"
        "        act_bot = -1;\n"
        "      }\n",
        1,
    ),
]


def _apply(path: Path, edits) -> None:
    text = path.read_text()
    if MARKER in text:
        return
    if MARKER_PREFIX in text:
        raise SystemExit(
            "patch_m5gfx: %s carries an older %s patch -- delete the M5GFX libdep and rebuild"
            % (path, MARKER_PREFIX)
        )
    for old, new, count in edits:
        found = text.count(old)
        if found != count:
            raise SystemExit(
                "patch_m5gfx: %s: expected %d of %r, found %d -- M5GFX moved, aborting"
                % (path, count, old[:60], found)
            )
        text = text.replace(old, new)
    path.write_text(text)
    print("Patched M5GFX (%s): %s" % (MARKER, path.relative_to(PROJECT_DIR)))


for base in PROJECT_DIR.glob(".pio/libdeps/*/M5GFX/src/lgfx/v1/platforms/esp32"):
    files = [
        (base / "Bus_EPD.h", BUS_HPP_EDITS),
        (base / "Bus_EPD.cpp", BUS_CPP_EDITS),
        (base / "Panel_EPD.hpp", HPP_EDITS),
        (base / "Panel_EPD.cpp", CPP_EDITS),
    ]
    if all(f.exists() for f, _ in files):
        for f, edits in files:
            _apply(f, edits)
