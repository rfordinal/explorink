# Crash reporting: what the device keeps, and how to read it

Two independent mechanisms record a crash. They have different coverage and
different failure modes. Know which one you are looking at.

| | `crash_report.txt` | ESP coredump |
|---|---|---|
| written by | our code, `lib/hal/HalSystem.cpp:96` | ESP-IDF, in the panic handler |
| lives on | SD card, `/crash_report.txt` | flash, partition `coredump` at `0xFF0000` |
| holds | version, panic reason, last log lines; on a C3 also the exception registers and the stack words that point into code (no raw stack since T-2113) | registers, every task's stack, full backtrace |
| readable | open the card | needs the matching ELF and a gdb |
| survives | until the next crash overwrites it | until the next **panic** overwrites it |
| backtrace on Xtensa | **no, never** | yes |
| watchdog reset | **not written at all** | written |

Rule of thumb: `crash_report.txt` tells you *when* and *what was happening*.
Only the coredump tells you *where*.

## `crash_report.txt`

`HalSystem::checkPanic()` (`lib/hal/HalSystem.cpp:96`) runs early in
`setup()` (`src/main.cpp:375`), right after the SD card comes up. If the boot
was a panic boot it writes the file and the device later shows
`CrashActivity` (`src/main.cpp:513`).

The file holds `TRAILINK_VERSION`, the panic reason, the tail of the log ring
buffer, and on a C3 a `Registers:` block and a `Code addresses on the stack`
block (below). The log tail is the useful part: it is the last thing
the firmware said before it died, and the first lines of the *new* boot are
appended to it, because the report is written after boot has started. The
timestamp resetting to `[1]` is where the crash was.

### No raw stack on the card, since T-2113

Until 2026-11-29 a C3 panic copied the first 1 KB above the faulting task's
stack pointer into RTC memory and the next boot wrote it, all of it, as a
`Stack memory:` hex dump. That 1 KB holds whatever the crashing frame held, and
the wallet keeps secrets on stacks for the length of a call: mbedtls's AES
context with the key in it, the walked unlock pattern and KDF buffers, and
during a wallet push NimBLE's 512-byte write buffer, which is document
plaintext. The card leaves the device. So the report no longer carries raw
stack words (`wallet-crypto.md`, "How a caller borrows K", has the decision).

What it carries instead, filled by `__wrap_panic_print_backtrace()` in
`lib/hal/HalSystem.cpp`:

```text
Registers:
MEPC 0x42xxxxxx  RA 0x42xxxxxx  SP 0x3FCxxxxx
MCAUSE 0x00000005  MTVAL 0x00000000

Code addresses on the stack (sp+offset: value):
+0012: 0x42xxxxxx
...
```

- `MEPC` is where it faulted, `RA` the caller. Feed both to `addr2line` with the
  matching ELF -- the archived one, never a rebuild.
- The list is every word in that same 1 KB that falls in the C3's code ranges
  (`SOC_IROM_LOW..HIGH`, `SOC_IRAM_LOW..HIGH`, `soc/soc.h`), at most 32, with its
  offset above `SP`. Those are the return-address candidates -- the part of the
  old dump that turned into a backtrace. Some are stale words, not live frames;
  read them as candidates, as before.
- Plain range compares, not `esp_ptr_executable()`: that one is an out-of-line
  flash function, and the panic handler may call IRAM code only.
- A random word lands in those ranges about once in 500. A key word or a
  plaintext word can therefore still appear as a "code address"; a single
  32-bit fragment, not a secret.

Anything a person needs beyond that -- locals, a pointer's target, another task
-- is in the flash coredump, which keeps every stack whole and is inside the
wallet's declared boundary (flash is readable with a cable in hand).

**Not yet seen on a board.** The format above is read off the code; no C3 has
panicked on this build.

### Gap 1: the stack dump is always empty on Xtensa

`__wrap_panic_print_backtrace()` (`lib/hal/HalSystem.cpp`) fills the
registers and the code-address list only under `#if __riscv`; the `#if !__riscv`
branch returns early on anything that is not RISC-V. The X4 and X3 are C3s and
get them. **The T5 S3 Pro and every other S3 board get nothing**, always, on
every crash.

So on an S3 the report has no `Registers:` block (and, before T-2113, an empty
`Stack memory:` block). That is not a fact about the crash. It is the tool not
filling it. Do not read anything into it.

### Gap 2: an empty panic reason means a CPU exception

`panicMessage` is only filled by our `__wrap_panic_abort()`
(`lib/hal/HalSystem.cpp:24`). In ESP-IDF 5.5.2, `panic_abort()` is reached only
from `esp_system_abort()`
(`components/esp_system/port/esp_system_chip.c:87`), which serves `abort()`,
`assert()`, ubsan and the stack-smash check.

A hardware CPU exception — LoadProhibited, StoreProhibited, IllegalInstruction,
InstFetchProhibited, alignment — does not go through it. So:

- **reason present** = an abort or an assertion
- **reason empty** = a CPU exception, and you need the coredump

### `exccause 0x41` is not always the debugger

`0x41` is a DebugException. A USB-JTAG unit raises it, so a dump taken with the
debug unit attached reads like an instrument artefact. **It is also how the
FreeRTOS end-of-stack watchpoint fires.** With
`CONFIG_FREERTOS_WATCHPOINT_END_OF_STACK=y` (on in our S3 builds) a write into
the last 32 bytes of any task's stack raises it
(`components/freertos/Kconfig`, `FREERTOS_WATCHPOINT_END_OF_STACK`, ESP-IDF
5.5.2). The serial panic line tells them apart:
`Debug exception reason: Stack canary watchpoint triggered (<task>)`
(`components/esp_system/port/arch/xtensa/panic_arch.c:147`). The coredump
alone does not. So for a `0x41`, get the serial line before blaming the cable.

BUG-039 was this: `ipc0` overflowed its 1,024 B stack while the BT controller
allocated its interrupt. Fixed by T-2086; the numbers are in
`map-memory.md`, "Measured: the S3 ipc0 stack after BLE init".

### Gap 3: a watchdog reset writes no report at all

`isRebootFromPanic()` (`lib/hal/HalSystem.cpp:149`) accepts only
`ESP_RST_PANIC` and `ESP_RST_CPU_LOCKUP`. But ESP-IDF sets three different
hints (`components/esp_system/panic.c:450-458`):

- interrupt watchdog -> `ESP_RST_INT_WDT`
- task watchdog -> `ESP_RST_TASK_WDT` (also set at
  `components/esp_system/task_wdt/task_wdt.c:379`)
- everything else -> `ESP_RST_PANIC`

Both watchdogs are armed in the effective config
(`CONFIG_ESP_INT_WDT_TIMEOUT_MS=300`, `CONFIG_ESP_TASK_WDT_PANIC=y`,
`CONFIG_ESP_TASK_WDT_TIMEOUT_S=5`). A five-second freeze
therefore resets the device, writes a **coredump**, and leaves **no SD report
and no crash screen**. It looks like a spontaneous reboot.

Tracked as T-234. Note also that the task watchdog sets `g_panic_abort = true`
directly instead of calling `panic_abort()`, so even if the reset reason were
accepted, the reason string would still be empty.

**Measured 2026-09-06, and it does not fit the five seconds above.** A WebDAV
`GET` blocked `loopTask`, and the abort printed **15.97 s** after the handler
logged its start:

```text
[179485] [DBG] [DAV] GET /trailink/base/13/4485/2842.tib
E (195459) task_wdt: Task watchdog got triggered ... - loopTask (CPU 1)
E (195459) task_wdt: Aborting.
```

Two things disagree with the config. The trigger named **`loopTask` (CPU 1)**,
while `sdkconfig.defaults:2375` subscribes only `CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU0`
and explicitly leaves CPU 1's idle task out -- so Arduino subscribes `loopTask`
itself, and possibly with a timeout this config never states. And the interval
was 16 s, not 5.

Two candidates, neither settled: the two log formats may be printing from
different clocks (`[nnn]` is Arduino `millis()`, `E (nnn)` is the IDF log
timestamp), or the effective timeout is not the 5 s written here. **Open.**
Settle it by printing `esp_task_wdt_status(nullptr)` and the effective timeout
once at boot, and by emitting both messages through one clock.

Until then, treat "a five-second freeze resets the device" as the configured
intent rather than an observed figure.

## Reading the coredump

Enabled on every environment: `partitions.csv:7` puts a 64 kB `coredump`
partition at `0xFF0000`, and the effective config sets
`CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH` with `..._DATA_FORMAT_ELF`.

**Where to read "the effective config", and where not to.** Check
`~/.platformio/packages/framework-arduinoespressif32-libs/esp32s3/sdkconfig` --
the framework's prebuilt config, on disk for anyone who has built once. The
firmware repo's own `sdkconfig.defaults` states the same values, but **do not
cite that one**: it is generated by `custom_sdkconfig` (`platformio.ini`,
`[base]`) and gitignored (`.gitignore:35`), so a fresh clone of this repo does
not have it and a reader cannot check a claim that points at it. Corrected
2026-09-01, after this doc was first written citing exactly that file.

**Corrected 2026-09-05: that file is shared mutable state, not a stable
artifact.** `framework-arduinoespressif32-libs/` holds one subtree per chip, and
a build rewrites the subtree for the chip it targets, so its contents are
whatever the last build on this machine left there -- any session, any branch,
any worktree. Both subtrees were observed swapping which one looked freshly
built inside one hour. It is still the right place to look, and still better
than the gitignored generated file, but a claim taken from it **names the date
it was read and says which environment had last built**. When the claim is
load-bearing, read the linked `firmware.elf` instead: the binary cannot drift.
See [`build-environments.md`](build-environments.md), "Where `custom_sdkconfig`
actually lands".

**Archive the ELF that matches what is on the board before you do anything
else.** `docs/firmware-builds/` in the parent repo, next to the `.bin`. Without
the exact ELF the coredump is a list of numbers. Rebuilding "the same commit"
is not good enough if the build is not byte-identical.

Where the evidence ends up, and in what order: `docs/crashes/README.md` in the
parent repo. One directory per crash, and the two steps with a deadline —
copying the SD files and pulling the coredump — come before any analysis.

Verified recipe, 2026-09-01:

```
# 1. take the X4 lock, identify the port (303a is an Espressif board)
udevadm info -q property -n /dev/ttyACM0 | grep ID_VENDOR_ID

# 2. read the partition (read-only; it does reset the board)
esptool --chip esp32s3 -p /dev/ttyACM0 read-flash 0xFF0000 0x10000 coredump.bin

# 3. release the lock, then decode
~/.platformio/penv/bin/esp-coredump --chip esp32s3 info_corefile \
  --gdb ~/.platformio/packages/tool-xtensa-esp-elf-gdb/bin/xtensa-esp32s3-elf-gdb \
  --core coredump.bin --core-format raw \
  --save-core core.elf \
  docs/firmware-builds/<the-matching>.elf
```

Two tooling notes:

- `esp-coredump` is not installed globally. It ships inside PlatformIO's venv at
  `~/.platformio/penv/bin/esp-coredump`.
- **gdb is not in the toolchain package.** `toolchain-xtensa-esp-elf` has gcc,
  objdump and readelf but no gdb, and `esp-coredump info_corefile` cannot work
  without one. Install it:
  `pio pkg install -g -t "platformio/tool-xtensa-esp-elf-gdb"`.

### Two traps in the output

**`.bss` is not captured.** `CONFIG_ESP_COREDUMP_CAPTURE_DRAM` is off, so only
task stacks and TCBs are in the dump. gdb will happily print a global as all
zeros — those zeros come from the ELF's NOBITS section, not from the device. A
claim about a global's value at crash time needs a register or a stack slot
behind it, not a `p someGlobal`.

**gdb's unwind of the crashed frame can be wrong.** When `pc` is 0 the
top frames print as `?? ()` with mangled addresses. Read the raw registers
instead: on Xtensa `a0` is the return address with the window bits set — clear
the top nibble to `0x4...` and resolve it with
`info symbol` / `info line *0x...`.

### It gets overwritten

`CONFIG_ESP_COREDUMP_FLASH_NO_OVERWRITE` is **not** set, so the next panic
replaces the dump. After a crash worth understanding, extract before doing
anything that might crash again.

An ordinary `write-flash 0x10000 app.bin` does not touch `0xFF0000` and is
safe. `esptool erase-flash` destroys the dump.

## A coredump can be stale, and it will not say so

The partition keeps the last panic from **any** build. A dump left by a firmware
you flashed over is still sitting there, and decoding it against today's ELF
produces plausible nonsense rather than an error.

Check the hash before decoding anything:

```
strings coredump.bin | grep -A1 ESP_CORE_DUMP_INFO   # 9 hex chars: the ELF that crashed
sha256sum firmware.elf | cut -c1-9                   # a candidate ELF
```

The note holds the first `CONFIG_APP_RETRIEVE_LEN_ELF_SHA` (9) characters of the
sha256 **of the ELF file itself**. Verified 2026-09-05 against the archived
2026-09-03 pair in `docs/crashes/2026-09-03-t5s3-tilesync/`, where both sides
read `e4342c4c3`.

The running build's own hash reads straight off flash, no serial console and no
firmware cooperation needed:

```
esptool --port /dev/ttyACM0 read-flash 0x10000 0x200 appdesc.bin
```

In that 512 bytes, `esp_app_desc_t` starts at `0x20`: version at `0x30`, project
name at `0x50`, build time at `0x70`, build date at `0x80`, idf version at
`0x90`, and `app_elf_sha256` at `0xB0`.

On 2026-09-05 flash said `d9bd3312...` and the coredump said `15463f308...`.
That is how a four-hour-old death was shown to have written no coredump at all,
before an hour went into decoding the wrong crash.

**The matching ELF is often already gone.** None of the ELFs on the laptop
matched `15463f308`, because the worktree that built it had been rebuilt since.
Do not rebuild the commit to get one back: see the warning above.

## A dead screen can be the ROM bootloader, not a hang

Closing a host serial capture toggles DTR and RTS, and on an S3 that drops the
board into download mode. The panel keeps its last image and the device answers
nothing -- over USB, over Wi-Fi, over anything. It reads exactly like a firmware
freeze, and it is not one.

The serial log names it plainly:

```text
rst:0x15 (USB_UART_CHIP_RESET),boot:0x1 (DOWNLOAD(USB/UART0))
waiting for download
```

Happened 2026-09-06 when a background capture process was killed mid-session.
The firmware had been healthy to the last line: `handleClient` ticking every
10 s, heap flat at 128,532 bytes, no watchdog line anywhere.

A reset or a power cycle brings it back. **Check the reset reason before opening
a crash investigation** -- and before blaming the firmware for a freeze a host
tool caused.

## No coredump and no report is itself evidence

`CONFIG_ESP_TASK_WDT_PANIC=y` with a 5 s timeout, and `CONFIG_ESP_INT_WDT=y` at
300 ms (`sdkconfig.default:1707-1712`), send a hung task or a blocked interrupt
through the panic handler -- which writes a coredump. So when a device dies and
**neither** file exists afterwards, a hang is ruled out. What remains is a reset
that bypasses the panic handler entirely: brownout (`CONFIG_BROWNOUT_DET=y`,
level 7, `sdkconfig.default:2947-2961`) or the rail simply going away.

Note what the brownout detector watches: the **3.3 V rail**, not the cell. A
healthy gauge reading does not contradict a brownout. On 2026-09-05 the battery
was at 3,922 mV and 75 % when the device died.

**The device records `esp_reset_reason()` nowhere that survives a reboot**, so
the last distinction -- brownout versus the rail going away -- is lost the moment
it boots again, and a dead device usually gets booted before anyone thinks to
look. Tracked as T-262 in the parent repo.

## Worked example

[`ble-deinit-crash.md`](ble-deinit-crash.md) is the first crash solved this
way: SD report said nothing (empty reason, empty stack, both by design on S3),
coredump named the task, the instruction and the NULL pointer in one pass.
