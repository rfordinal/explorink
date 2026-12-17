"""
PlatformIO pre-build script: make Panel_EPD's scan cost scale with what changed
(T5 S3 Pro partial refresh). docs/t5s3-partial-refresh.md, section 9.

Why: every pass clocks all 540 rows through one esp_lcd transaction each.
Three edits, all judged on board B's glass (2026-12-14, section 9 of
docs/t5s3-partial-refresh.md):

1. Panel_EPD::task_update tracks the rows it armed since the panel last went
   idle and runs blit_dmabuf only inside that range. Outside it a row is all
   no-op, which is what blit_dmabuf would have produced.
2. Bus_EPD::skipScanLine advances the gate with a bare CKV pulse in epdiy's
   I2S shape (CKV high about 4 us here, 4.5 us there; LE held low), after two
   real zero rows. Every gate row still gets its pulse; only the transfer is
   skipped.
3. epd_min_pass_us puts a floor under the pass. The pass period is the dose a
   waveform step delivers, so a short scoped pass under-doses: changed text
   went grey with no floor and black at 34 ms. The driver sets the floor.
   It is not applied to a frame's last pass (epd_floor_last_pass, default
   false): that pass drives only no-ops (blit_dmabuf found no active pixel),
   so padding it is dead time. Dropping it saved 29 ms of panel task a window
   (386 -> 357 ms, boards A and B, 2026-12-17) with text judged black on both.

What the skip buys: a floored pass no longer follows the CPU clock. An
unskipped pass runs 34-43 ms with it, a floored one about 39 ms (426 ms over
11 passes, board B, 2026-12-14). The same window took 479-525 ms without the
skip, CPU clock not controlled in either run, so the saving at full clock is
[open]. It cannot go below the floor. Still rows are no longer scanned
either (OpenTrailPaper skips for that reason). This first read "net effect
nil by design", which the measurements beside it never supported. lgfx::epd_scan_scope turns edits 1 and 2
off for an A/B on one binary (CMD:EPDWIN in a devel build); it defaults to
off so a patched libdep behaves as stock for a branch that does not know it.

Idempotent by a versioned marker; aborts the build if an anchor is missing,
because a half-patched Panel_EPD.cpp is worse than an unpatched one.
"""

import re
from pathlib import Path

Import("env")  # noqa: F821 (SCons-injected global)

PROJECT_DIR = Path(env.subst("$PROJECT_DIR"))  # noqa: F821
# Bump the suffix whenever the edits change. A tree patched by an older
# version carries the bare prefix, and the script refuses it instead of
# stacking new edits on old ones: delete .pio/libdeps/<env>/M5GFX and rebuild,
# PlatformIO reinstalls it pristine.
MARKER_PREFIX = "EXPLORINK_SCAN_SCOPE"
MARKER = MARKER_PREFIX + "_V6"

HPP_EDITS = [
    (
        "  struct Panel_EPD : public Panel_HasBuffer\n  {",
        "  // " + MARKER + ": see scripts/patch_m5gfx.py in the firmware repo.\n"
        "  extern volatile bool epd_scan_scope;\n"
        "  extern volatile uint32_t epd_min_pass_us;\n"
        "  extern volatile uint32_t epd_skip_zero_rows;\n"
        "  extern volatile bool epd_floor_last_pass;\n"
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
    # Bench knobs for the skip pulse, read by skipScanLine. Defaults are the
    # shipped pulse; CMD:EPDSKIP changes them on a devel build so the first
    # pulse's three differences can be bisected on the glass without a reflash.
    (
        "class Bus_EPD : public Bus_NULL\n",
        "// " + MARKER + "\n"
        "extern volatile uint32_t epd_skip_ckv_us;\n"
        "extern volatile bool epd_skip_le_raise;\n"
        "\n"
        "class Bus_EPD : public Bus_NULL\n",
        1,
    ),
    (
        "  void writeScanLine(const uint8_t *data, uint32_t length);\n",
        "  void writeScanLine(const uint8_t *data, uint32_t length);\n"
        "  // " + MARKER + ": advance the gate one row without a transfer.\n"
        "  void skipScanLine(void);\n",
        1,
    ),
]

# A skipped row is a bare gate pulse, copied from epdiy's I2S path
# (src/output_i2s/render_i2s.c, i2s_skip_row: pulse_ckv_ticks(45, 5), RMT at
# 0.1 us a tick = 4.5 us high, 0.5 us low, LE held low as epdiy leaves it
# after its latch pulse, and only after two real zero rows). Here CKV is high
# for delayMicroseconds(4) plus two GPIO writes, so about 4 us, not 4.5: that
# is what was judged on the glass. The source latch
# keeps the zeros the last transfer left, so the gate row it selects is driven
# with a no-op. writeScanLine drops LE itself, and its ISR raises it again.
#
# The first version (20256f7d) held CKV high 2 us, raised LE after it, and
# skipped after one zero row instead of two. It was blamed for grey text on
# board B; that test had no clean frame and carried grey left by windows run
# without the pass floor. Put back with CMD:EPDSKIP 2 1 1 1 on 2026-12-17,
# clean frame first, the text stayed black: the short pass was the cause,
# not the pulse (docs/t5s3-partial-refresh.md, 9c). epdiy's shape stays as
# the reference. epd_skip_ckv_us, epd_skip_le_raise and epd_skip_zero_rows
# keep the three differences switchable on a bench build. Do not change
# the pulse without judging text on the glass.
BUS_CPP_EDITS = [
    (
        "bool Bus_EPD::init(void)\n{",
        "// " + MARKER + "\n"
        "volatile uint32_t epd_skip_ckv_us = 4;\n"
        "volatile bool epd_skip_le_raise = false;\n"
        "\n"
        "void Bus_EPD::skipScanLine(void)\n"
        "{\n"
        "  while (_bus_busy) { taskYIELD(); }\n"
        "  lgfx::gpio_lo(_config.pin_le);\n"
        "  lgfx::gpio_hi(_config.pin_ckv);\n"
        "  lgfx::delayMicroseconds(epd_skip_ckv_us);\n"
        "  lgfx::gpio_lo(_config.pin_ckv);\n"
        "  if (epd_skip_le_raise) {\n"
        "    lgfx::gpio_hi(_config.pin_le);\n"
        "    lgfx::delayMicroseconds(3);\n"
        "  } else {\n"
        "    lgfx::delayMicroseconds(1);\n"
        "  }\n"
        "}\n"
        "\n"
        "bool Bus_EPD::init(void)\n{",
        1,
    ),
]

CPP_EDITS = [
    # A floor under the pass length. On an active-matrix panel a pixel holds
    # the source level from one gate pulse to the next, so the dose one LUT
    # step delivers is the pass period. Scoping the scan makes a small band's
    # pass short (9 ms against 34-43 ms for a whole panel, board B
    # 2026-12-14) and the tables were tuned at the long one. The driver sets
    # the floor; 0 leaves the pass as short as the work.
    (
        "      vTaskDelay(1);\n      bus->scanlineDone();\n      bus->endTransaction();\n",
        "      if (epd_min_pass_us && (remain || epd_floor_last_pass)) {\n"
        "        while ((uint32_t)(lgfx::micros() - pass_start) + 1500u < epd_min_pass_us) { vTaskDelay(1); }\n"
        "        while ((uint32_t)(lgfx::micros() - pass_start) < epd_min_pass_us) {}\n"
        "      }\n"
        "      vTaskDelay(1);\n      bus->scanlineDone();\n      bus->endTransaction();\n",
        1,
    ),
    # Globals, ahead of task_update and still inside lgfx::v1.
    (
        "  void Panel_EPD::task_update(Panel_EPD* me)\n  {",
        "  // " + MARKER + "\n"
        "  // Off by default: .pio/libdeps outlives a branch switch, so a patched\n"
        "  // library must behave as stock until the driver that knows about it\n"
        "  // switches it on (LgfxEpdDriver::applyScanScope).\n"
        "  volatile bool epd_scan_scope = false;\n"
        "  volatile uint32_t epd_min_pass_us = 0;\n"
        "  volatile uint32_t epd_skip_zero_rows = 2;\n"
        "  volatile bool epd_floor_last_pass = false;\n"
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
        "      int zero_rows = 0;\n"
        "      if (frame_passes == 0) frame_start_us = lgfx::micros();\n"
        "      ++frame_passes;\n"
        "      const uint32_t pass_start = lgfx::micros();\n",
        1,
    ),
    (
        "        if (blit_dmabuf(dma_buf, &me->_step_framebuf[(y * memory_w >> 1) * 2], me->_lut_2pixel, w)) {\n"
        "          remain = true;\n"
        "        }\n",
        "        if (!scope || ((int32_t)y >= act_top && (int32_t)y <= act_bot)) {\n"
        "          ++frame_blit_rows;\n"
        "          zero_rows = 0;\n"
        "          if (blit_dmabuf(dma_buf, &me->_step_framebuf[(y * memory_w >> 1) * 2], me->_lut_2pixel, w)) {\n"
        "            remain = true;\n"
        "          }\n"
        "        } else if (zero_rows >= (int)epd_skip_zero_rows) {\n"
        "          bus->scanlineDone();\n"
        "          bus->skipScanLine();\n"
        "          continue;\n"
        "        } else {\n"
        "          memset(dma_buf, 0, w * sizeof(uint32_t));\n"
        "          ++zero_rows;\n"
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
    # Whole-token match: a substring test would let a future _V30 pass as _V3.
    if re.search(re.escape(MARKER) + r"\b", text):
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
