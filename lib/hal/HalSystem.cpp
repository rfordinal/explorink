#include "HalSystem.h"

#include <string>

#include "Arduino.h"
#include "HalStorage.h"
#include "Logging.h"
#include "esp_debug_helpers.h"
#include "esp_private/esp_cpu_internal.h"
#include "esp_private/esp_system_attr.h"
#include "esp_private/panic_internal.h"

#if __riscv
#include "soc/soc.h"
#endif

// What a C3 panic keeps for the card report, and what it no longer does.
//
// **No raw stack words since T-2113.** Until then this copied the first 1 KB
// above the faulting task's stack pointer into RTC memory, and the next boot
// wrote it as hex to `/crash_report.txt`. That 1 KB is wherever the crash
// happened, so it held whatever that frame held: mbedtls's AES context with the
// wallet key in it during every cipher call, the walked unlock pattern and the
// KDF buffers, and during a wallet push NimBLE's 512-byte write buffer, i.e.
// document plaintext (security review, 2026-11-28). The card leaves the device;
// it is the one place the wallet promises never holds the key or a document in
// the clear (docs/wallet-crypto.md, "The threat boundary, first").
//
// What stays is what a person decoding the crash used out of that dump: the
// exception registers and the words that point into code, which are the
// return-address candidates addr2line turns into a backtrace. A random 32-bit
// word lands in the C3's code ranges about once in 500 (8.4 MB of 4 GB,
// soc/soc.h), so a key word can still slip through as one of them -- 32 bits of
// 256 at an unknown position, which does not shorten a search for the rest.
// The flash core dump keeps every task's stack whole; that is inside the
// declared boundary, and it is where a full investigation reads from
// (docs/crash-reporting.md).
#define MAX_PANIC_CODE_WORDS 32
// How far above sp to look. The same 1 KB the raw dump covered, so the
// backtrace candidates reach as deep as they did before.
#define PANIC_SCAN_BYTES 1024

struct PanicRegs {
  uint32_t mepc;    // where it faulted
  uint32_t ra;      // who called the faulting function
  uint32_t sp;      // the stack the words below are offsets into
  uint32_t mcause;  // why
  uint32_t mtval;   // the faulting address or instruction, for the causes that set it
};
struct PanicCodeWord {
  uint16_t offset;  // bytes above sp; 0xFFFF ends the list
  uint32_t value;
};

RTC_NOINIT_ATTR char panicMessage[256];
// `valid` is separate from the registers because an all-zero register set is a
// legitimate (if odd) frame; RTC_NOINIT memory holds garbage after power-up.
RTC_NOINIT_ATTR uint32_t panicRegsValid;
RTC_NOINIT_ATTR PanicRegs panicRegs;
RTC_NOINIT_ATTR PanicCodeWord panicCodeWords[MAX_PANIC_CODE_WORDS];

static constexpr uint32_t kPanicRegsMagic = 0x52454753;  // "REGS"

extern "C" {

void __real_panic_abort(const char* message);
void __real_panic_print_backtrace(const void* frame, int core);

static DRAM_ATTR const char PANIC_REASON_UNKNOWN[] = "(unknown panic reason)";
void IRAM_ATTR __wrap_panic_abort(const char* message) {
  if (!message) message = PANIC_REASON_UNKNOWN;
  // IRAM-safe bounded copy (strncpy is not IRAM-safe in panic context)
  int i = 0;
  for (; i < (int)sizeof(panicMessage) - 1 && message[i]; i++) {
    panicMessage[i] = message[i];
  }
  panicMessage[i] = '\0';

  __real_panic_abort(message);
}

void IRAM_ATTR __wrap_panic_print_backtrace(const void* frame, int core) {
  if (!frame) {
    __real_panic_print_backtrace(frame, core);
    return;
  }

#if !__riscv
  __real_panic_print_backtrace(frame, core);
  return;
#else
  const RvExcFrame* f = (const RvExcFrame*)frame;
  panicRegs.mepc = (uint32_t)f->mepc;
  panicRegs.ra = (uint32_t)f->ra;
  panicRegs.sp = (uint32_t)f->sp;
  panicRegs.mcause = (uint32_t)f->mcause;
  panicRegs.mtval = (uint32_t)f->mtval;
  panicRegsValid = kPanicRegsMagic;

  // Only words that point into code. Plain range compares, not
  // esp_ptr_executable(): that one is an out-of-line flash function, and this
  // runs in the panic handler, where only IRAM code is safe to call.
  const uint32_t sp = panicRegs.sp;
  int kept = 0;
  for (uint32_t x = 0; x < PANIC_SCAN_BYTES && kept < MAX_PANIC_CODE_WORDS; x += sizeof(uint32_t)) {
    const uint32_t w = *(const uint32_t*)(sp + x);
    const bool inIrom = w >= SOC_IROM_LOW && w < SOC_IROM_HIGH;
    const bool inIram = w >= SOC_IRAM_LOW && w < SOC_IRAM_HIGH;
    if (!inIrom && !inIram) continue;
    panicCodeWords[kept].offset = (uint16_t)x;
    panicCodeWords[kept].value = w;
    kept++;
  }
  if (kept < MAX_PANIC_CODE_WORDS) panicCodeWords[kept].offset = 0xFFFF;

  __real_panic_print_backtrace(frame, core);
#endif
}
}

namespace HalSystem {

void begin() {
  // This is mostly for the first boot, we need to initialize the panic info and logs to empty state
  // If we reboot from a panic state, we want to keep the panic info until we successfully dump it to the SD card, use
  // `clearPanic()` to clear it after dumping
  if (!isRebootFromPanic()) {
    clearPanic();
  } else {
    // Panic reboot: preserve logs and panic info, but clamp logHead in case the
    // panic occurred before begin() ever ran (e.g. in a static constructor).
    // If logHead was out of range, logMessages is also garbage — clear it so
    // getLastLogs() does not dump corrupt data into the crash report.
    if (sanitizeLogHead()) {
      clearLastLogs();
    }
  }
}

void checkPanic() {
  if (isRebootFromPanic()) {
    auto panicInfo = getPanicInfo(true);
    auto file = Storage.open("/crash_report.txt", O_WRITE | O_CREAT | O_TRUNC);
    if (file) {
      file.write(panicInfo.c_str(), panicInfo.size());
      file.close();
      LOG_INF("SYS", "Dumped panic info to SD card");
    } else {
      LOG_ERR("SYS", "Failed to open crash_report.txt for writing");
    }
  }
}

void clearPanic() {
  panicMessage[0] = '\0';
  panicRegsValid = 0;
  panicCodeWords[0].offset = 0xFFFF;
  clearLastLogs();
}

std::string getPanicInfo(bool full) {
  if (!full) {
    return panicMessage;
  } else {
    std::string info;

    info += "TrailInk version: " TRAILINK_VERSION;
    info += "\n\nPanic reason: " + std::string(panicMessage);
    info += "\n\nLast logs:\n" + getLastLogs();

    auto toHex = [](uint32_t value) {
      char buffer[9];
      snprintf(buffer, sizeof(buffer), "%08X", value);
      return std::string(buffer);
    };
    // Registers and code-address words only; no raw stack (T-2113, the comment
    // above PanicRegs). Empty on an S3, which fills neither.
    if (panicRegsValid == kPanicRegsMagic) {
      info += "\n\nRegisters:\n";
      info += "MEPC 0x" + toHex(panicRegs.mepc) + "  RA 0x" + toHex(panicRegs.ra) + "  SP 0x" + toHex(panicRegs.sp) +
              "\nMCAUSE 0x" + toHex(panicRegs.mcause) + "  MTVAL 0x" + toHex(panicRegs.mtval) + "\n";
      info += "\nCode addresses on the stack (sp+offset: value):\n";
      for (size_t i = 0; i < MAX_PANIC_CODE_WORDS; i++) {
        if (panicCodeWords[i].offset == 0xFFFF) break;
        char line[32];
        snprintf(line, sizeof(line), "+%04u: 0x%08lX\n", static_cast<unsigned>(panicCodeWords[i].offset),
                 static_cast<unsigned long>(panicCodeWords[i].value));
        info += line;
      }
    }

    return info;
  }
}

bool isRebootFromPanic() {
  const auto resetReason = esp_reset_reason();
  return resetReason == ESP_RST_PANIC || resetReason == ESP_RST_CPU_LOCKUP;
}

}  // namespace HalSystem
