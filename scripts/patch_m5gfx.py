"""
PlatformIO pre-build script: scope Panel_EPD's per-pass blit to the rows that
can still hold a pixel mid-waveform (T5 S3 Pro partial refresh).

Why this exists: on the T5 S3 Pro a pass costs 34 ms and 82-89 % of that is
`blit_dmabuf` re-reading the whole 1,036.8 kB step framebuffer, one row at a
time, whether or not anything in the row is armed (measured 2026-09-09,
`docs/t5s3-partial-refresh.md`, "The scan is 34 ms a pass"). The S3 LCD
peripheral still has to clock all 540 rows, so the rows are still sent -- but a
row nothing was armed in since the panel last went idle reads back as all
no-op, and a memset of 240 bytes gives the same bytes without the PSRAM sweep.

The patch tracks, inside `task_update`, the union of rows the arming loops
actually armed since the last pass that left nothing in flight, and blits only
those. Everything else is the library's own code. It also exports three
counters for the last finished frame (passes, rows blitted, scan time) so the
saving is measured on the board rather than argued.

A runtime switch, `lgfx::epd_scan_scope`, turns the scoping off so the same
binary can be timed both ways (`CMD:EPDWIN` in a devel build).

Idempotent by marker; aborts the build if an anchor is missing, because a
half-patched Panel_EPD.cpp is worse than an unpatched one.
"""

from pathlib import Path

Import("env")  # noqa: F821 (SCons-injected global)

PROJECT_DIR = Path(env.subst("$PROJECT_DIR"))  # noqa: F821
MARKER = "EXPLORINK_SCAN_SCOPE"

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
        "          if (blit_dmabuf(dma_buf, &me->_step_framebuf[(y * memory_w >> 1) * 2], me->_lut_2pixel, w)) {\n"
        "            remain = true;\n"
        "          }\n"
        "        } else {\n"
        "          memset(dma_buf, 0, w * sizeof(uint32_t));\n"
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
    hpp = base / "Panel_EPD.hpp"
    cpp = base / "Panel_EPD.cpp"
    if hpp.exists() and cpp.exists():
        _apply(hpp, HPP_EDITS)
        _apply(cpp, CPP_EDITS)
