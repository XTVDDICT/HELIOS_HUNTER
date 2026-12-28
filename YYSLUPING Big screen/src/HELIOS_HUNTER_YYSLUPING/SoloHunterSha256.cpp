#include "SoloHunterSha256.h"

#if defined(CONFIG_IDF_TARGET_ESP32)

#include <sha/sha_parallel_engine.h>
#include <esp_private/esp_crypto_lock_internal.h>
#include <hal/sha_ll.h>
#include <soc/dport_access.h>
#include <soc/dport_reg.h>
#include <soc/hwcrypto_reg.h>
#include <mbedtls/sha256.h>
#include <esp_chip_info.h>
#include <atomic>
#include <stddef.h>

// Match ESP-IDF's DPORT read workaround, protecting only the two bus reads,
// never the mining batch. a8 is the result; psReg must be a spare register.
#if SOC_DPORT_WORKAROUND && !defined(CONFIG_ESP_SYSTEM_SINGLE_CORE_MODE)
#define HELIOS_SHA_READ(base, offset, psReg) \
      "rsil " psReg ", " XTSTR(SOC_DPORT_WORKAROUND_DIS_INTERRUPT_LVL) "\n" \
      "movi a8, 0x3ff40078\n" \
      "l32i.n a8, a8, 0\n" \
      "l32i.n a8, " base ", " offset "\n" \
      "wsr.ps " psReg "\n" \
      "rsync\n"
#else
#define HELIOS_SHA_READ(base, offset, psReg) \
      "l32i.n a8, " base ", " offset "\n"
#endif

// Numeric labels are local to the next/previous matching occurrence in GAS.
// Bound each SAFE-mode wait independently; a12 is reserved for the countdown.
#define HELIOS_SHA_WAIT_IDLE \
      "movi.n   a12, 1\n" \
      "slli     a12, a12, 12\n" \
      "90:\n" \
      HELIOS_SHA_READ("a5", "12", "a11") \
      "beqz.n   a8, 91f\n" \
      "addi.n   a12, a12, -1\n" \
      "bnez.n   a12, 90b\n" \
      "j        16f\n" \
      "91:\n"

struct PipelinedV2Context {
  uint32_t header[20];
  uint32_t nonce;
  uint32_t budget;
  uint32_t run;
  uint32_t pad;
  uint32_t checksum;
};

extern "C" uint32_t pipelined_hw_mine_classic_v2(
    volatile uint32_t*, PipelinedV2Context*);
extern "C" uint32_t pipelined_hw_mine_classic_v2_margin(
    volatile uint32_t*, PipelinedV2Context*);

namespace {

bool hardwareLocked = false;
bool timedPipeline = false;
std::atomic<bool> nativeDportReads{false};
std::atomic<bool> referenceNativePipeline{false};
std::atomic<const char*> referenceValidation{"NOT TESTED"};
std::atomic<uint32_t> detectedChipRevision{0};
bool nativeReadsRejected = false;
std::atomic<const char*> lastFault{"NONE"};
std::atomic<const char*> lastFallback{"NONE"};
std::atomic<const char*> lastSelfTestFailure{"NONE"};
std::atomic<uint32_t> recoveryCount{0};
SoloHunterSha256Failure firstFailure;
std::atomic<bool> failureCaptured{false};
constexpr uint32_t SHA_IDLE_SPIN_LIMIT = 4096;
constexpr uint8_t FAST_SELF_TEST_ATTEMPTS = 3;
constexpr uint32_t CANDIDATE_HEALTH_WINDOW = 256;
constexpr uint32_t CANDIDATE_FAILURE_LIMIT = 8;

enum class FastPipeline : uint8_t {
  Legacy,
  PipelinedV2Fast,
  PipelinedV2Margin,
};

std::atomic<FastPipeline> fastPipeline{FastPipeline::Legacy};
std::atomic<uint32_t> candidateHealthHits{0};
std::atomic<uint32_t> candidateHealthFailures{0};

struct PipelineArgs {
  volatile uint32_t* shaBase;
  const uint32_t* header;
  uint32_t nonce;
  uint32_t limit;
  uint32_t filterMask;
  uint32_t hashes;
  uint32_t found;
};

static_assert(sizeof(PipelineArgs) == 28, "ESP32 pipeline arguments changed");

static_assert(offsetof(PipelinedV2Context, nonce) == 80,
              "Pipelined-v2 nonce offset changed");
static_assert(offsetof(PipelinedV2Context, budget) == 84,
              "Pipelined-v2 budget offset changed");
static_assert(offsetof(PipelinedV2Context, run) == 88,
              "Pipelined-v2 run offset changed");
static_assert(offsetof(PipelinedV2Context, pad) == 92,
              "Pipelined-v2 pad offset changed");
static_assert(sizeof(PipelinedV2Context) == 100,
              "Pipelined-v2 context size changed");

using PipelinedV2Function =
    uint32_t (*)(volatile uint32_t*, PipelinedV2Context*);

bool softwareReferenceSha256(const uint8_t* input, size_t length,
                             uint8_t output[32]);

void resetShaPeripheral() {
  // AES/TLS shares these clock/reset registers. Use the same RCC lock as
  // ESP-IDF, and never assert SECUREBOOT reset (it also affects other crypto).
  SHA_RCC_ATOMIC() {
    sha_ll_enable_bus_clock(true);
    sha_ll_reset_register();
  }
}

bool waitForShaIdle() {
  for (uint32_t spin = 0; spin < SHA_IDLE_SPIN_LIMIT; ++spin) {
    if (DPORT_REG_READ(SHA_TEXT_BASE + 156) == 0) return true;
  }
  return false;
}

bool prepareShaPeripheral() {
  // The engine reservations keep SHA clocked. Rewriting the shared control
  // registers each batch can race the other core's AES clock/reset updates.
  if (waitForShaIdle()) return true;

  // A stuck BUSY bit must never trap the high-priority mining task until the
  // watchdog reboots the device. Reset only the SHA peripheral and retry.
  resetShaPeripheral();
  return waitForShaIdle();
}

bool tryLockShaHardware() {
  if (!esp_sha_try_lock_engine(SHA1)) return false;
  if (!esp_sha_try_lock_engine(SHA2_256)) {
    esp_sha_unlock_engine(SHA1);
    return false;
  }
  // SHA-384 and SHA-512 share the third physical engine on classic ESP32.
  if (!esp_sha_try_lock_engine(SHA2_384)) {
    esp_sha_unlock_engine(SHA2_256);
    esp_sha_unlock_engine(SHA1);
    return false;
  }
  return true;
}

void unlockShaHardware() {
  esp_sha_unlock_engine(SHA2_384);
  esp_sha_unlock_engine(SHA2_256);
  esp_sha_unlock_engine(SHA1);
}

void readDigest(uint8_t output[32]) {
  // ESP-IDF keeps the complete interrupt-masked read in IRAM. Do not mask
  // interrupts around our flash-resident caller or its byte conversions.
  uint32_t words[8];
  esp_dport_access_read_buffer(words, SHA_TEXT_BASE, 8);
  for (size_t i = 0; i < 8; ++i) {
    const uint32_t word = __builtin_bswap32(words[i]);
    memcpy(output + i * sizeof(word), &word, sizeof(word));
  }
}

__attribute__((noinline)) IRAM_ATTR void runPollingPipeline(PipelineArgs& args) {
  // Register scheduling follows the pipelined hardware-SHA technique used by
  // BitsyMiner (Justin Williams, GPL-3.0-or-later). Prepare SHA_TEXT while the
  // engine is busy, then synchronize before issuing the next command.
  __asm__ __volatile__(
      "l32i     a3,  %[args], 0\n"
      "l32i     a4,  %[args], 4\n"
      "l32i     a2,  %[args], 8\n"
      "l32i     a7,  %[args], 12\n"
      "l32i     a9,  %[args], 16\n"
      "movi     a5,  144\n"
      "add.n    a5,  a5, a3\n"
      "movi.n   a6,  0\n"
      "movi.n   a10, 1\n"

      "10:\n"
      // Load block one and start the first compression.
      "l32i.n   a8,  a4, 0\n"
      "s32i.n   a8,  a3, 0\n"
      "l32i.n   a8,  a4, 4\n"
      "s32i.n   a8,  a3, 4\n"
      "l32i.n   a8,  a4, 8\n"
      "s32i.n   a8,  a3, 8\n"
      "l32i.n   a8,  a4, 12\n"
      "s32i.n   a8,  a3, 12\n"
      "l32i.n   a8,  a4, 16\n"
      "s32i.n   a8,  a3, 16\n"
      "l32i.n   a8,  a4, 20\n"
      "s32i.n   a8,  a3, 20\n"
      "l32i.n   a8,  a4, 24\n"
      "s32i.n   a8,  a3, 24\n"
      "l32i.n   a8,  a4, 28\n"
      "s32i.n   a8,  a3, 28\n"
      "l32i.n   a8,  a4, 32\n"
      "s32i.n   a8,  a3, 32\n"
      "l32i.n   a8,  a4, 36\n"
      "s32i.n   a8,  a3, 36\n"
      "l32i.n   a8,  a4, 40\n"
      "s32i.n   a8,  a3, 40\n"
      "l32i.n   a8,  a4, 44\n"
      "s32i.n   a8,  a3, 44\n"
      "l32i.n   a8,  a4, 48\n"
      "s32i.n   a8,  a3, 48\n"
      "l32i.n   a8,  a4, 52\n"
      "s32i.n   a8,  a3, 52\n"
      "l32i.n   a8,  a4, 56\n"
      "s32i.n   a8,  a3, 56\n"
      "l32i.n   a8,  a4, 60\n"
      "s32i.n   a8,  a3, 60\n"
      "s32i.n   a10, a5, 0\n"
      "memw\n"

      // SAFE mode does not overwrite TEXT until compression has finished.
      HELIOS_SHA_WAIT_IDLE
      "l32i     a8,  a4, 64\n"
      "s32i.n   a8,  a3, 0\n"
      "l32i     a8,  a4, 68\n"
      "s32i.n   a8,  a3, 4\n"
      "l32i     a8,  a4, 72\n"
      "s32i.n   a8,  a3, 8\n"
      "s32i.n   a2,  a3, 12\n"
      "movi.n   a8,  1\n"
      "slli     a8,  a8, 31\n"
      "s32i.n   a8,  a3, 16\n"
      "movi.n   a8,  0\n"
      "s32i.n   a8,  a3, 20\n"
      "s32i.n   a8,  a3, 24\n"
      "s32i.n   a8,  a3, 28\n"
      "s32i.n   a8,  a3, 32\n"
      "s32i.n   a8,  a3, 36\n"
      "s32i.n   a8,  a3, 40\n"
      "s32i.n   a8,  a3, 44\n"
      "s32i.n   a8,  a3, 48\n"
      "s32i.n   a8,  a3, 52\n"
      "s32i.n   a8,  a3, 56\n"
      "movi     a8,  640\n"
      "s32i.n   a8,  a3, 60\n"

      "s32i.n   a10, a5, 4\n"
      "memw\n"

      HELIOS_SHA_WAIT_IDLE
      "s32i.n   a10, a5, 8\n"
      "memw\n"
      HELIOS_SHA_WAIT_IDLE

      // SHA_LOAD replaced words 0-7 with the first digest. Words 9-14
      // are already zero from the tail block, so only padding changes.
      "movi.n   a8,  1\n"
      "slli     a8,  a8, 31\n"
      "s32i.n   a8,  a3, 32\n"
      "movi     a8,  256\n"
      "s32i.n   a8,  a3, 60\n"
      "s32i.n   a10, a5, 0\n"
      "memw\n"

      // Account for this nonce while the second SHA is running.
      "addi.n   a6,  a6, 1\n"
      "addi.n   a2,  a2, 1\n"
      "addi.n   a7,  a7, -1\n"

      HELIOS_SHA_WAIT_IDLE
      "s32i.n   a10, a5, 8\n"
      "memw\n"
      HELIOS_SHA_WAIT_IDLE

      // Only return hashes that can still meet the current pool target.
      HELIOS_SHA_READ("a3", "28", "a11")
      "and      a8,  a8, a9\n"
      "beqz.n   a8,  17f\n"
      "beqz.n   a7,  18f\n"
      "j        10b\n"

      "16:\n"
      "movi.n   a8,  2\n"
      "s32i.n   a8,  %[args], 24\n"
      "j        19f\n"
      "17:\n"
      "movi.n   a8,  1\n"
      "s32i.n   a8,  %[args], 24\n"
      "j        19f\n"
      "18:\n"
      "movi.n   a8,  0\n"
      "s32i.n   a8,  %[args], 24\n"
      "19:\n"
      "s32i.n   a2,  %[args], 8\n"
      "s32i.n   a6,  %[args], 20\n"
      "memw\n"
      :
      : [args] "r"(&args)
      : "a2", "a3", "a4", "a5", "a6", "a7", "a8", "a9", "a10",
        "a11", "a12", "memory");
}

// Keep the recovered native loop in flash, matching the saved fast ELF.
// This alignment is a performance ABI: unrelated assets and UI code must not
// be allowed to move the hot loop to a slower instruction-cache position.
// It never masks interrupts; guarded DPORT reads remain in the IRAM loop.
__attribute__((noinline, aligned(32))) void runReferenceNativePipeline(PipelineArgs& args) {
  // At the standard 240/80 MHz clocks, fixed command spacing removes polling
  // and nonessential MEMW stalls. START commands retain an ordering fence
  // because SHA_TEXT is overwritten while their compression is in flight.
  // A multi-nonce self-test gates this path on every individual chip.
  // The measured 920 kH/s image begins useful assembly at cache-line offset
  // 17. The compiler's five-byte entry plus these twelve bytes preserves that
  // exact offset while the function itself remains locked to 32-byte alignment.
  __asm__ __volatile__(
      "nop.n\n"
      "nop.n\n"
      "nop.n\n"
      "nop.n\n"
      "nop.n\n"
      "nop.n\n"
      "l32i     a3,  %[args], 0\n"
      "l32i     a4,  %[args], 4\n"
      "l32i     a2,  %[args], 8\n"
      "l32i     a7,  %[args], 12\n"
      "l32i     a9,  %[args], 16\n"
      "movi     a5,  144\n"
      "add.n    a5,  a5, a3\n"
      "movi.n   a10, 1\n"
      "movi.n   a11, 1\n"
      "slli     a11, a11, 31\n"
      "movi     a12, 640\n"
      "movi     a13, 256\n"
      "movi.n   a14, 0\n"

      // Prime the pipeline with the fixed first 64 bytes.
      "l32i.n   a8,  a4, 0\n"
      "s32i.n   a8,  a3, 0\n"
      "l32i.n   a8,  a4, 4\n"
      "s32i.n   a8,  a3, 4\n"
      "l32i.n   a8,  a4, 8\n"
      "s32i.n   a8,  a3, 8\n"
      "l32i.n   a8,  a4, 12\n"
      "s32i.n   a8,  a3, 12\n"
      "l32i.n   a8,  a4, 16\n"
      "s32i.n   a8,  a3, 16\n"
      "l32i.n   a8,  a4, 20\n"
      "s32i.n   a8,  a3, 20\n"
      "l32i.n   a8,  a4, 24\n"
      "s32i.n   a8,  a3, 24\n"
      "l32i.n   a8,  a4, 28\n"
      "s32i.n   a8,  a3, 28\n"
      "l32i.n   a8,  a4, 32\n"
      "s32i.n   a8,  a3, 32\n"
      "l32i.n   a8,  a4, 36\n"
      "s32i.n   a8,  a3, 36\n"
      "l32i.n   a8,  a4, 40\n"
      "s32i.n   a8,  a3, 40\n"
      "l32i.n   a8,  a4, 44\n"
      "s32i.n   a8,  a3, 44\n"
      "l32i.n   a8,  a4, 48\n"
      "s32i.n   a8,  a3, 48\n"
      "l32i.n   a8,  a4, 52\n"
      "s32i.n   a8,  a3, 52\n"
      "l32i.n   a8,  a4, 56\n"
      "s32i.n   a8,  a3, 56\n"
      "l32i.n   a8,  a4, 60\n"
      "s32i.n   a8,  a3, 60\n"
      "s32i.n   a10, a5, 0\n"
      "memw\n"
      // Give SHA time to latch TEXT before the tail overwrites it. Without
      // this window the timed self-test falls back to the polling engine.
      ".rept 12\n"
      "nop.n\n"
      ".endr\n"

      "20:\n"
      // Stage the nonce-bearing tail during the first compression.
      "l32i     a8,  a4, 64\n"
      "s32i.n   a8,  a3, 0\n"
      "l32i     a8,  a4, 68\n"
      "s32i.n   a8,  a3, 4\n"
      "l32i     a8,  a4, 72\n"
      "s32i.n   a8,  a3, 8\n"
      "s32i.n   a2,  a3, 12\n"
      "s32i.n   a11, a3, 16\n"
      "s32i.n   a14, a3, 20\n"
      "s32i.n   a14, a3, 24\n"
      "s32i.n   a14, a3, 28\n"
      "s32i.n   a14, a3, 32\n"
      "s32i.n   a14, a3, 36\n"
      "s32i.n   a14, a3, 40\n"
      "s32i.n   a14, a3, 44\n"
      "s32i.n   a14, a3, 48\n"
      "s32i.n   a14, a3, 52\n"
      "s32i.n   a14, a3, 56\n"
      "s32i.n   a12, a3, 60\n"
      ".rept 16\n"
      "nop.n\n"
      ".endr\n"
      "s32i.n   a10, a5, 4\n"

      // Allow the tail compression to finish before loading its digest.
      ".rept 64\n"
      "nop.n\n"
      ".endr\n"

      "s32i.n   a10, a5, 8\n"
      ".rept 12\n"
      "nop.n\n"
      ".endr\n"

      // Words 0-7 now hold the first digest; finish its padded block.
      "s32i.n   a11, a3, 32\n"
      "s32i.n   a13, a3, 60\n"
      "s32i.n   a10, a5, 0\n"
      "memw\n"

      "addi.n   a2,  a2, 1\n"
      ".rept 48\n"
      "nop.n\n"
      ".endr\n"

      // Stage the upper half of the next fixed block while SHA is busy.
      "l32i.n   a8,  a4, 32\n"
      "s32i.n   a8,  a3, 32\n"
      "l32i.n   a8,  a4, 36\n"
      "s32i.n   a8,  a3, 36\n"
      "l32i.n   a8,  a4, 40\n"
      "s32i.n   a8,  a3, 40\n"
      "l32i.n   a8,  a4, 44\n"
      "s32i.n   a8,  a3, 44\n"
      "l32i.n   a8,  a4, 48\n"
      "s32i.n   a8,  a3, 48\n"
      "l32i.n   a8,  a4, 52\n"
      "s32i.n   a8,  a3, 52\n"
      "l32i.n   a8,  a4, 56\n"
      "s32i.n   a8,  a3, 56\n"
      "l32i.n   a8,  a4, 60\n"
      "s32i.n   a8,  a3, 60\n"
      "s32i.n   a10, a5, 8\n"
      ".rept 16\n"
      "nop.n\n"
      ".endr\n"

      "l16ui    a8,  a3, 28\n"
      "and      a8,  a8, a9\n"
      "beqz.n   a8,  22f\n"
      "beq      a2,  a7, 23f\n"

      // Complete the next fixed block and immediately restart the pipeline.
      "l32i.n   a8,  a4, 0\n"
      "s32i.n   a8,  a3, 0\n"
      "l32i.n   a8,  a4, 4\n"
      "s32i.n   a8,  a3, 4\n"
      "l32i.n   a8,  a4, 8\n"
      "s32i.n   a8,  a3, 8\n"
      "l32i.n   a8,  a4, 12\n"
      "s32i.n   a8,  a3, 12\n"
      "l32i.n   a8,  a4, 16\n"
      "s32i.n   a8,  a3, 16\n"
      "l32i.n   a8,  a4, 20\n"
      "s32i.n   a8,  a3, 20\n"
      "l32i.n   a8,  a4, 24\n"
      "s32i.n   a8,  a3, 24\n"
      "l32i.n   a8,  a4, 28\n"
      "s32i.n   a8,  a3, 28\n"
      "s32i.n   a10, a5, 0\n"
      "memw\n"
      ".rept 12\n"
      "nop.n\n"
      ".endr\n"
      "j        20b\n"

      "22:\n"
      "movi.n   a8,  1\n"
      "s32i.n   a8,  %[args], 24\n"
      "j        24f\n"
      "23:\n"
      "movi.n   a8,  0\n"
      "s32i.n   a8,  %[args], 24\n"
      "24:\n"
      "s32i.n   a2,  %[args], 8\n"
      "memw\n"
      :
      : [args] "r"(&args)
      : "a2", "a3", "a4", "a5", "a6", "a7", "a8", "a9", "a10",
        "a11", "a12", "a13", "a14", "memory");
}

template <bool GuardedRead>
__attribute__((noinline)) IRAM_ATTR void runTimedPipeline(PipelineArgs& args) {
  // Retain the reference build's fixed command spacing and START fences.
  // noinline keeps the assembly in IRAM instead of a flash-resident caller.
  // A multi-nonce self-test gates this path on every individual chip.
  __asm__ __volatile__(
      "l32i     a3,  %[args], 0\n"
      "l32i     a4,  %[args], 4\n"
      "l32i     a2,  %[args], 8\n"
      "l32i     a7,  %[args], 12\n"
      "l32i     a9,  %[args], 16\n"
      "movi     a5,  144\n"
      "add.n    a5,  a5, a3\n"
      "movi.n   a10, 1\n"
      "movi.n   a11, 1\n"
      "slli     a11, a11, 31\n"
      "movi     a12, 640\n"
      "movi     a13, 256\n"
      "movi.n   a14, 0\n"

      // Prime the pipeline with the fixed first 64 bytes.
      "l32i.n   a8,  a4, 0\n"
      "s32i.n   a8,  a3, 0\n"
      "l32i.n   a8,  a4, 4\n"
      "s32i.n   a8,  a3, 4\n"
      "l32i.n   a8,  a4, 8\n"
      "s32i.n   a8,  a3, 8\n"
      "l32i.n   a8,  a4, 12\n"
      "s32i.n   a8,  a3, 12\n"
      "l32i.n   a8,  a4, 16\n"
      "s32i.n   a8,  a3, 16\n"
      "l32i.n   a8,  a4, 20\n"
      "s32i.n   a8,  a3, 20\n"
      "l32i.n   a8,  a4, 24\n"
      "s32i.n   a8,  a3, 24\n"
      "l32i.n   a8,  a4, 28\n"
      "s32i.n   a8,  a3, 28\n"
      "l32i.n   a8,  a4, 32\n"
      "s32i.n   a8,  a3, 32\n"
      "l32i.n   a8,  a4, 36\n"
      "s32i.n   a8,  a3, 36\n"
      "l32i.n   a8,  a4, 40\n"
      "s32i.n   a8,  a3, 40\n"
      "l32i.n   a8,  a4, 44\n"
      "s32i.n   a8,  a3, 44\n"
      "l32i.n   a8,  a4, 48\n"
      "s32i.n   a8,  a3, 48\n"
      "l32i.n   a8,  a4, 52\n"
      "s32i.n   a8,  a3, 52\n"
      "l32i.n   a8,  a4, 56\n"
      "s32i.n   a8,  a3, 56\n"
      "l32i.n   a8,  a4, 60\n"
      "s32i.n   a8,  a3, 60\n"
      "s32i.n   a10, a5, 0\n"
      "memw\n"
      // Retain the validated command spacing before TEXT is reused.
      ".rept 12\n"
      "nop.n\n"
      ".endr\n"

      "20:\n"
      // Stage the nonce-bearing tail during the first compression.
      "l32i     a8,  a4, 64\n"
      "s32i.n   a8,  a3, 0\n"
      "l32i     a8,  a4, 68\n"
      "s32i.n   a8,  a3, 4\n"
      "l32i     a8,  a4, 72\n"
      "s32i.n   a8,  a3, 8\n"
      "s32i.n   a2,  a3, 12\n"
      "s32i.n   a11, a3, 16\n"
      "s32i.n   a14, a3, 20\n"
      "s32i.n   a14, a3, 24\n"
      "s32i.n   a14, a3, 28\n"
      "s32i.n   a14, a3, 32\n"
      "s32i.n   a14, a3, 36\n"
      "s32i.n   a14, a3, 40\n"
      "s32i.n   a14, a3, 44\n"
      "s32i.n   a14, a3, 48\n"
      "s32i.n   a14, a3, 52\n"
      "s32i.n   a14, a3, 56\n"
      "s32i.n   a12, a3, 60\n"
      ".rept 16\n"
      "nop.n\n"
      ".endr\n"
      "s32i.n   a10, a5, 4\n"

      // Allow the tail compression to finish before loading its digest.
      ".rept 64\n"
      "nop.n\n"
      ".endr\n"

      "s32i.n   a10, a5, 8\n"
      ".rept 12\n"
      "nop.n\n"
      ".endr\n"

      // Words 0-7 now hold the first digest; finish its padded block.
      "s32i.n   a11, a3, 32\n"
      "s32i.n   a13, a3, 60\n"
      "s32i.n   a10, a5, 0\n"
      "memw\n"

      "addi.n   a2,  a2, 1\n"
      ".rept 48\n"
      "nop.n\n"
      ".endr\n"

      // Stage the upper half of the next fixed block while SHA is busy.
      "l32i.n   a8,  a4, 32\n"
      "s32i.n   a8,  a3, 32\n"
      "l32i.n   a8,  a4, 36\n"
      "s32i.n   a8,  a3, 36\n"
      "l32i.n   a8,  a4, 40\n"
      "s32i.n   a8,  a3, 40\n"
      "l32i.n   a8,  a4, 44\n"
      "s32i.n   a8,  a3, 44\n"
      "l32i.n   a8,  a4, 48\n"
      "s32i.n   a8,  a3, 48\n"
      "l32i.n   a8,  a4, 52\n"
      "s32i.n   a8,  a3, 52\n"
      "l32i.n   a8,  a4, 56\n"
      "s32i.n   a8,  a3, 56\n"
      "l32i.n   a8,  a4, 60\n"
      "s32i.n   a8,  a3, 60\n"
      "s32i.n   a10, a5, 8\n"
      ".rept 16\n"
      "nop.n\n"
      ".endr\n"

      // CPU-3.10 is fixed in revision 3.0. Select the specialization once
      // per batch, not a branch per nonce; retain the original LOAD delay.
      ".if %[guardedRead]\n"
      HELIOS_SHA_READ("a3", "28", "a6")
      ".else\n"
      "l32i.n   a8,  a3, 28\n"
      ".endif\n"
      "and      a8,  a8, a9\n"
      "beqz.n   a8,  22f\n"
      "beq      a2,  a7, 23f\n"

      // Complete the next fixed block and immediately restart the pipeline.
      "l32i.n   a8,  a4, 0\n"
      "s32i.n   a8,  a3, 0\n"
      "l32i.n   a8,  a4, 4\n"
      "s32i.n   a8,  a3, 4\n"
      "l32i.n   a8,  a4, 8\n"
      "s32i.n   a8,  a3, 8\n"
      "l32i.n   a8,  a4, 12\n"
      "s32i.n   a8,  a3, 12\n"
      "l32i.n   a8,  a4, 16\n"
      "s32i.n   a8,  a3, 16\n"
      "l32i.n   a8,  a4, 20\n"
      "s32i.n   a8,  a3, 20\n"
      "l32i.n   a8,  a4, 24\n"
      "s32i.n   a8,  a3, 24\n"
      "l32i.n   a8,  a4, 28\n"
      "s32i.n   a8,  a3, 28\n"
      "s32i.n   a10, a5, 0\n"
      "memw\n"
      ".rept 12\n"
      "nop.n\n"
      ".endr\n"
      "j        20b\n"

      "22:\n"
      "movi.n   a8,  1\n"
      "s32i.n   a8,  %[args], 24\n"
      "j        24f\n"
      "23:\n"
      "movi.n   a8,  0\n"
      "s32i.n   a8,  %[args], 24\n"
      "24:\n"
      "s32i.n   a2,  %[args], 8\n"
      "memw\n"
      :
      : [args] "r"(&args), [guardedRead] "i"(GuardedRead ? 1 : 0)
      : "a2", "a3", "a4", "a5", "a6", "a7", "a8", "a9", "a10",
        "a11", "a12", "a13", "a14", "memory");
}

PipelinedV2Function selectedPipelinedV2Function() {
  switch (fastPipeline.load()) {
    case FastPipeline::PipelinedV2Fast:
      return pipelined_hw_mine_classic_v2;
    case FastPipeline::PipelinedV2Margin:
      return pipelined_hw_mine_classic_v2_margin;
    default:
      return nullptr;
  }
}

bool computeReferenceDoubleHash(const uint32_t headerSwapped[20],
                                uint32_t nonce, uint8_t output[32]) {
  uint8_t header[80];
  for (size_t i = 0; i < 20; ++i) {
    const uint32_t nativeWord = __builtin_bswap32(headerSwapped[i]);
    memcpy(header + i * sizeof(nativeWord), &nativeWord,
           sizeof(nativeWord));
  }
  for (size_t i = 0; i < 4; ++i) {
    header[76 + i] = static_cast<uint8_t>(nonce >> (i * 8));
  }
  uint8_t first[32];
  return softwareReferenceSha256(header, sizeof(header), first) &&
         softwareReferenceSha256(first, sizeof(first), output);
}

bool runPipelinedV2Locked(const uint32_t headerSwapped[20],
                          uint32_t& nextNonceSwapped, uint32_t maxHashes,
                          SoloHunterSha256Result& result,
                          bool readFinalDigest) {
  PipelinedV2Function function = selectedPipelinedV2Function();
  if (function == nullptr) return false;

  PipelinedV2Context context = {};
  memcpy(context.header, headerSwapped, sizeof(context.header));
  context.nonce = nextNonceSwapped;
  context.budget = maxHashes;
  context.run = 1;
  context.pad = 0x80000000U;

  const uint32_t candidate =
      function(reinterpret_cast<volatile uint32_t*>(SHA_TEXT_BASE), &context);
  nextNonceSwapped = context.nonce;
  result.hashes = maxHashes - context.budget;
  result.candidate = candidate != 0;
  result.candidateConfirmed = true;

  if ((result.candidate || readFinalDigest) && result.hashes != 0) {
    result.nonce = __builtin_bswap32(nextNonceSwapped - 1);
    if (!computeReferenceDoubleHash(headerSwapped, result.nonce,
                                    result.hash)) {
      return false;
    }
    if (result.candidate) {
      result.candidateConfirmed =
          result.hash[30] == 0 && result.hash[31] == 0;
    }
  }
  return result.hashes != 0;
}

bool mineLocked(const uint32_t headerSwapped[20],
                uint32_t& nextNonceSwapped, uint16_t leadingZeroMask,
                uint32_t maxHashes, SoloHunterSha256Result& result,
                bool readFinalDigest = false) {
  if (maxHashes == 0) return false;
  result.candidate = false;
  result.candidateConfirmed = true;
  result.hashes = 0;

  PipelineArgs args;
  args.shaBase = reinterpret_cast<volatile uint32_t*>(SHA_TEXT_BASE);
  args.header = headerSwapped;
  args.nonce = nextNonceSwapped;
  args.limit = maxHashes;
  args.filterMask = leadingZeroMask;
  args.hashes = 0;
  args.found = 0;
  const uint32_t startingNonce = args.nonce;

  if (!prepareShaPeripheral()) return false;
  // The measured v2 loop uses a fixed 16-bit filter. Pools with an unusually
  // easy target retain the legacy variable-mask loop so no valid share can be
  // skipped.
  if (timedPipeline && leadingZeroMask == 0xFFFFU &&
      selectedPipelinedV2Function() != nullptr) {
    return runPipelinedV2Locked(headerSwapped, nextNonceSwapped, maxHashes,
                                result, readFinalDigest);
  }
  if (timedPipeline) {
    // The timed loop compares directly against an exclusive end nonce. This
    // removes both a counter increment and a countdown instruction per hash.
    args.limit = args.nonce + maxHashes;
    if (nativeDportReads.load()) {
      if (referenceNativePipeline.load()) {
        runReferenceNativePipeline(args);
      } else {
        runTimedPipeline<false>(args);
      }
    } else {
      runTimedPipeline<true>(args);
    }
    args.hashes = args.nonce - startingNonce;
  } else {
    runPollingPipeline(args);
  }
  if (args.found == 2) {
    lastFault.store("POLLING BUSY TIMEOUT");
    resetShaPeripheral();
    return false;
  }
  nextNonceSwapped = args.nonce;
  result.hashes = args.hashes;
  result.candidate = args.found != 0;
  if (result.candidate || readFinalDigest) {
    // Fixed-cycle filtering is the hot path, but a full digest snapshot must
    // wait for LOAD to finish. This runs only at a candidate/test boundary.
    if (!waitForShaIdle()) {
      lastFault.store("DIGEST READ BUSY TIMEOUT");
      return false;
    }
    result.nonce = __builtin_bswap32(nextNonceSwapped - 1);
    readDigest(result.hash);
  }
  return true;
}

bool genesisSelfTest() {
  static const uint8_t genesisHeader[80] = {
      0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3b, 0xa3, 0xed, 0xfd,
      0x7a, 0x7b, 0x12, 0xb2, 0x7a, 0xc7, 0x2c, 0x3e, 0x67, 0x76,
      0x8f, 0x61, 0x7f, 0xc8, 0x1b, 0xc3, 0x88, 0x8a, 0x51, 0x32,
      0x3a, 0x9f, 0xb8, 0xaa, 0x4b, 0x1e, 0x5e, 0x4a, 0x29, 0xab,
      0x5f, 0x49, 0xff, 0xff, 0x00, 0x1d, 0x1d, 0xac, 0x2b, 0x7c};
  static const uint8_t expectedHash[32] = {
      0x6f, 0xe2, 0x8c, 0x0a, 0xb6, 0xf1, 0xb3, 0x72, 0xc1, 0xa6,
      0xa2, 0x46, 0xae, 0x63, 0xf7, 0x4f, 0x93, 0x1e, 0x83, 0x65,
      0xe1, 0x5a, 0x08, 0x9c, 0x68, 0xd6, 0x19, 0x00, 0x00, 0x00,
      0x00, 0x00};

  uint32_t swappedHeader[20];
  for (size_t i = 0; i < 20; ++i) {
    uint32_t word;
    memcpy(&word, genesisHeader + i * 4, sizeof(word));
    swappedHeader[i] = __builtin_bswap32(word);
  }

  constexpr uint32_t SELF_TEST_HASHES = 513;
  uint32_t nonce =
      __builtin_bswap32(0x7c2bac1d) - (SELF_TEST_HASHES - 1);
  SoloHunterSha256Result result;
  if (!mineLocked(swappedHeader, nonce, 0xFFFF, SELF_TEST_HASHES, result)) {
    return false;
  }
  return result.candidate && result.hashes == SELF_TEST_HASHES &&
         result.nonce == 0x7c2bac1d &&
         memcmp(result.hash, expectedHash, sizeof(expectedHash)) == 0;
}

bool softwareReferenceSha256(const uint8_t* input, size_t length,
                             uint8_t output[32]) {
  mbedtls_sha256_context context;
  mbedtls_sha256_init(&context);
  int result = mbedtls_sha256_starts(&context, 0);
#if defined(MBEDTLS_SHA256_ALT)
#if SOC_SHA_SUPPORT_PARALLEL_ENG
  // This diagnostic must not depend on the peripheral it is checking.
  context.mode = ESP_MBEDTLS_SHA256_SOFTWARE;
#else
  mbedtls_sha256_free(&context);
  return false;
#endif
#endif
  if (result == 0) result = mbedtls_sha256_update(&context, input, length);
  if (result == 0) result = mbedtls_sha256_finish(&context, output);
  mbedtls_sha256_free(&context);
  return result == 0;
}

void captureVariedFailure(const char* reason, uint32_t seed,
                         uint32_t before, uint32_t next,
                         const uint32_t words[20], const uint8_t header[80],
                         const SoloHunterSha256Result& result,
                         const uint8_t expected[32]) {
  if (failureCaptured.load(std::memory_order_acquire)) return;
  SoloHunterSha256Failure record;
  record.reason = reason;
  record.timing = !timedPipeline ? "POLLING" :
      (nativeDportReads.load() ?
          (referenceNativePipeline.load() ? "REFERENCE_NATIVE_DPORT"
                                          : "NATIVE_DPORT")
          : "GUARDED_DPORT");
  record.uptimeMs = millis();
  record.seed = seed;
  record.startNonceSwapped = before;
  record.nextNonceSwapped = next;
  record.nonce = result.nonce;
  record.hashes = result.hashes;
  record.candidate = result.candidate;
  memcpy(record.referenceHeader, header, sizeof(record.referenceHeader));
  for (size_t i = 0; i < 20; ++i) {
    const uint32_t word = __builtin_bswap32(words[i]);
    memcpy(record.hardwareHeader + i * sizeof(word), &word, sizeof(word));
  }
  for (size_t i = 0; i < 4; ++i) {
    record.hardwareHeader[76 + i] =
        static_cast<uint8_t>(result.nonce >> (i * 8));
  }
  memcpy(record.hardwareHash, result.hash, sizeof(record.hardwareHash));
  memcpy(record.referenceHash, expected, sizeof(record.referenceHash));
  record.rereadValid = waitForShaIdle();
  if (record.rereadValid) readDigest(record.rereadHash);
  uint8_t first[32];
  record.softwareReferenceOk =
      softwareReferenceSha256(header, 80, first) &&
      softwareReferenceSha256(first, sizeof(first), record.softwareHash);
  // One mining-thread writer; publish once, then keep the record immutable.
  firstFailure = record;
  failureCaptured.store(true, std::memory_order_release);
}

bool failVariedSelfTest(const char* reason) {
  lastSelfTestFailure.store(reason);
  return false;
}

bool variedHeaderSelfTest() {
  // Check full digests after long, uninterrupted runs with nonzero headers,
  // including nonce wraparound. All SHA engines are reserved here, so the
  // mbedTLS reference falls back to software rather than testing against itself.
  for (uint32_t seed = 0; seed < 8; ++seed) {
    uint8_t header[80];
    uint32_t words[20];
    uint32_t pattern = 0x9E3779B9U ^ seed;
    for (size_t i = 0; i < sizeof(header); ++i) {
      pattern ^= pattern << 13;
      pattern ^= pattern >> 17;
      pattern ^= pattern << 5;
      header[i] = static_cast<uint8_t>(pattern);
    }
    for (size_t i = 0; i < 20; ++i) {
      uint32_t word;
      memcpy(&word, header + i * 4, sizeof(word));
      words[i] = __builtin_bswap32(word);
    }
    uint32_t next = seed == 0 ? 0xFFFFF800U : pattern;
    uint32_t remaining = 4096;
    while (remaining != 0) {
      const uint32_t before = next;
      SoloHunterSha256Result result;
      if (!mineLocked(words, next, 0xFFFF, remaining, result, true)) {
        return failVariedSelfTest("VARIED PIPELINE ERROR");
      }
      if (result.hashes == 0 || result.hashes > remaining ||
          next != before + result.hashes ||
          result.nonce != __builtin_bswap32(next - 1)) {
        return failVariedSelfTest("VARIED NONCE ACCOUNTING");
      }
      for (size_t i = 0; i < 4; ++i) {
        header[76 + i] = static_cast<uint8_t>(result.nonce >> (i * 8));
      }
      uint8_t first[32];
      uint8_t expected[32];
      if (mbedtls_sha256(header, sizeof(header), first, 0) != 0 ||
          mbedtls_sha256(first, sizeof(first), expected, 0) != 0) {
        return failVariedSelfTest("VARIED REFERENCE ERROR");
      }
      if (memcmp(result.hash, expected, sizeof(expected)) != 0) {
        captureVariedFailure("VARIED DIGEST MISMATCH", seed, before, next,
                            words, header, result, expected);
        return failVariedSelfTest("VARIED DIGEST MISMATCH");
      }
      if (result.candidate != (expected[30] == 0 && expected[31] == 0)) {
        captureVariedFailure("VARIED FILTER MISMATCH", seed, before, next,
                            words, header, result, expected);
        return failVariedSelfTest("VARIED FILTER MISMATCH");
      }
      remaining -= result.hashes;
    }
  }
  return true;
}

bool hardwareSelfTest() {
  if (!genesisSelfTest()) {
    lastSelfTestFailure.store("GENESIS");
    return false;
  }
  if (!variedHeaderSelfTest()) {
    return false;
  }
  return true;
}

bool pipelinedV2KnownAnswerSelfTest() {
  PipelinedV2Function function = selectedPipelinedV2Function();
  if (function == nullptr) return true;

  // For this deterministic header these are the only low-16-bit candidates
  // in the 262,144-nonce test range. Detecting an extra candidate or missing
  // one catches timing errors that a handful of full-digest checks can miss.
  static const uint32_t expected[] = {
      0xA94CU, 0xE496U, 0x1F476U, 0x302F0U, 0x35AF9U, 0x3CF5CU};
  constexpr uint32_t first = 0x1000U;
  PipelinedV2Context context = {};
  for (uint32_t i = 0; i < 19; ++i) {
    context.header[i] = 0x9E3779B9U * (i + 1);
  }
  context.nonce = first;
  context.budget = 262144U;
  context.run = 1;
  context.pad = 0x80000000U;

  resetShaPeripheral();
  size_t found = 0;
  while (context.budget != 0 &&
         function(reinterpret_cast<volatile uint32_t*>(SHA_TEXT_BASE),
                  &context) != 0) {
    if (found >= sizeof(expected) / sizeof(expected[0]) ||
        context.nonce - 1U - first != expected[found]) {
      lastSelfTestFailure.store("PIPELINED V2 KAT");
      return false;
    }
    ++found;
  }
  const bool passed =
      found == sizeof(expected) / sizeof(expected[0]) &&
      context.budget == 0;
  if (!passed) lastSelfTestFailure.store("PIPELINED V2 KAT");
  return passed;
}

bool currentPipelineSelfTest() {
  return pipelinedV2KnownAnswerSelfTest() && hardwareSelfTest();
}

void recordFallback(const char* reason) {
  lastFault.store(reason);
  lastFallback.store(reason);
}

bool revalidateCurrentPipeline() {
  for (uint8_t attempt = 0; attempt < FAST_SELF_TEST_ATTEMPTS; ++attempt) {
    resetShaPeripheral();
    if (currentPipelineSelfTest()) {
      lastSelfTestFailure.store("NONE");
      return true;
    }
    if (attempt + 1 < FAST_SELF_TEST_ATTEMPTS) {
      vTaskDelay(pdMS_TO_TICKS(1));
    }
  }
  return false;
}

bool selectValidatedFastPipeline() {
  referenceNativePipeline.store(false);
  if (nativeDportReads.load()) {
    fastPipeline.store(FastPipeline::PipelinedV2Fast);
    if (revalidateCurrentPipeline()) {
      referenceValidation.store("PIPELINED V2 FAST");
      return true;
    }

    fastPipeline.store(FastPipeline::PipelinedV2Margin);
    if (revalidateCurrentPipeline()) {
      referenceValidation.store("PIPELINED V2 MARGIN");
      return true;
    }

    // Preserve the exact 920 kH/s loop as the first non-v2 fallback.
    fastPipeline.store(FastPipeline::Legacy);
    referenceNativePipeline.store(true);
    if (revalidateCurrentPipeline()) {
      referenceValidation.store("LEGACY REFERENCE");
      return true;
    }
    referenceNativePipeline.store(false);
  }

  fastPipeline.store(FastPipeline::Legacy);
  referenceValidation.store(nativeDportReads.load()
                                ? "LEGACY NATIVE"
                                : "LEGACY GUARDED");
  return revalidateCurrentPipeline();
}

}  // namespace

bool soloHunterSha256GetFailure(SoloHunterSha256Failure& output) {
  if (!failureCaptured.load(std::memory_order_acquire)) return false;
  output = firstFailure;
  return true;
}

bool soloHunterSha256Begin() {
  if (hardwareLocked) return true;
  esp_chip_info_t chip = {};
  esp_chip_info(&chip);
  detectedChipRevision.store(chip.revision);
  if (!tryLockShaHardware()) return false;
  timedPipeline = getCpuFrequencyMhz() == 240 &&
                  getApbFrequency() == 80000000;
  // Generic Arduino builds target old ESP32s, so their compile-time DPORT
  // workaround remains enabled even on v3 silicon. Revision uses MXX units.
  // https://docs.espressif.com/projects/esp-chip-errata/en/latest/esp32/03-errata-description/esp32/cpu-read-error-of-dual-core-cpu.html
  nativeDportReads.store(timedPipeline && chip.model == CHIP_ESP32 &&
                        chip.revision >= 300 && !nativeReadsRejected);
  if (!timedPipeline) recordFallback("CLOCKS NOT 240/80 MHZ");
  fastPipeline.store(FastPipeline::Legacy);
  referenceNativePipeline.store(false);
  candidateHealthHits.store(0);
  candidateHealthFailures.store(0);
  const bool ok = timedPipeline ? selectValidatedFastPipeline()
                                : hardwareSelfTest();
  if (ok) {
    // Keep SHA reserved for mining so concurrent TLS uses software SHA.
    hardwareLocked = true;
    lastFallback.store("NONE");
  } else {
    recordFallback(timedPipeline ? "FAST STARTUP RETRIES EXHAUSTED"
                                 : "SAFE STARTUP SELF-TEST FAILED");
    unlockShaHardware();
  }
  return ok;
}

bool soloHunterSha256Mine(const uint32_t headerSwapped[20],
                           uint32_t& nextNonceSwapped,
                           uint16_t leadingZeroMask, uint32_t maxHashes,
                           SoloHunterSha256Result& result) {
  if (!hardwareLocked) return false;
  return mineLocked(headerSwapped, nextNonceSwapped, leadingZeroMask,
                    maxHashes, result);
}

bool soloHunterSha256FastPathActive() {
  return hardwareLocked && timedPipeline;
}

bool soloHunterSha256Recover() {
  recoveryCount.fetch_add(1);
  lastFault.store("CANDIDATE HASH MISMATCH");
  if (!hardwareLocked) return soloHunterSha256Begin();

  // A transient mismatch must not permanently demote a proven FAST device.
  // Reset and fully validate the same pipeline several times. If it remains
  // invalid, release hardware temporarily; the miner retries FAST later.
  bool ok = timedPipeline ? revalidateCurrentPipeline()
                          : (resetShaPeripheral(), hardwareSelfTest());
  if (!ok && timedPipeline) ok = selectValidatedFastPipeline();
  if (ok) {
    candidateHealthHits.store(0);
    candidateHealthFailures.store(0);
    lastFallback.store("NONE");
    return true;
  }

  recordFallback(timedPipeline ? "FAST RECOVERY RETRIES EXHAUSTED"
                               : "SAFE RECOVERY SELF-TEST FAILED");
  hardwareLocked = false;
  unlockShaHardware();
  return false;
}

bool soloHunterSha256RecordCandidateValidation(bool confirmed) {
  if (!hardwareLocked) return false;
  const uint32_t failures =
      confirmed ? candidateHealthFailures.load()
                : candidateHealthFailures.fetch_add(1) + 1;
  const uint32_t hits = candidateHealthHits.fetch_add(1) + 1;
  if (hits < CANDIDATE_HEALTH_WINDOW) return false;

  candidateHealthHits.store(0);
  candidateHealthFailures.store(0);
  if (failures < CANDIDATE_FAILURE_LIMIT) return false;

  lastFault.store("PERSISTENT CANDIDATE MISMATCH");
  return true;
}

const char* soloHunterSha256LastFault() {
  return lastFault.load();
}

const char* soloHunterSha256LastFallback() {
  return lastFallback.load();
}

const char* soloHunterSha256LastSelfTestFailure() {
  return lastSelfTestFailure.load();
}

const char* soloHunterSha256Timing() {
  if (!hardwareLocked) return "SOFTWARE";
  if (!timedPipeline) return "POLLING";
  if (fastPipeline.load() == FastPipeline::PipelinedV2Fast) {
    return "PIPELINED_V2_247";
  }
  if (fastPipeline.load() == FastPipeline::PipelinedV2Margin) {
    return "PIPELINED_V2_257";
  }
  if (!nativeDportReads.load()) return "GUARDED_DPORT";
  return referenceNativePipeline.load() ? "REFERENCE_NATIVE_DPORT"
                                        : "NATIVE_DPORT";
}

const char* soloHunterSha256ReferenceValidation() {
  return referenceValidation.load();
}

uint32_t soloHunterSha256ChipRevision() {
  return detectedChipRevision.load();
}

uint32_t soloHunterSha256RecoveryCount() {
  return recoveryCount.load();
}

#undef HELIOS_SHA_READ
#undef HELIOS_SHA_WAIT_IDLE

#elif defined(CONFIG_IDF_TARGET_ESP32S3)

// ESP32-S3 hardware SHA-256d miner. Unlike the classic ESP32, the S3 SHA
// accelerator has separately writable SHA_H registers, so the first SHA-256
// block (the 64-byte header prefix) is compressed once per batch into a
// midstate. Each nonce then takes two hardware blocks: block 2 of the header
// (CONTINUE) and the padded first digest (START). The hot loop lives in
// HeliosS3Sha.S and overlaps next-block register fills with engine busy time.
//
// The engine is shared with mbedTLS through esp_sha_acquire/release_hardware().
// The lock is held for short chunks only, so HTTPS balance fetches and the
// web server keep working while mining.

#include <esp_chip_info.h>
#include <atomic>
#include <stddef.h>
#include <string.h>

extern "C" void esp_sha_acquire_hardware(void);
extern "C" void esp_sha_release_hardware(void);

namespace {

constexpr uint32_t S3_SHA_BASE = 0x6003B000u;
constexpr uint32_t S3_REG_MODE = 0x00u;
constexpr uint32_t S3_REG_BUSY = 0x18u;
constexpr uint32_t S3_REG_H = 0x40u;
constexpr uint32_t S3_REG_TEXT = 0x80u;
constexpr uint32_t S3_CHUNK_NONCES = 2048u;
constexpr uint32_t S3_CANDIDATE_HEALTH_WINDOW = 256u;
constexpr uint32_t S3_CANDIDATE_FAILURE_LIMIT = 8u;

// Byte layout is shared with HeliosS3Sha.S (fixed offsets).
struct S3MineContext {
  uint32_t mid[8];   // 0x00: SHA_H-format midstate (byte-swapped SHA words)
  uint32_t tail[3];  // 0x20: raw little-endian header words 16..18
  uint32_t nonce;    // 0x2C: native nonce (header bytes 76..79 little-endian)
  uint32_t budget;   // 0x30: remaining hashes in this batch
  uint32_t status;   // 0x34: 0 done, 1 candidate, 2 busy timeout
  uint32_t c80;      // 0x38: 0x00000080 (byte-swapped SHA 0x80000000)
  uint32_t c640;     // 0x3C: 0x80020000 (byte-swapped 640-bit length)
  uint32_t c256;     // 0x40: 0x00010000 (byte-swapped 256-bit length)
};

static_assert(offsetof(S3MineContext, tail) == 0x20, "S3 context layout");
static_assert(offsetof(S3MineContext, nonce) == 0x2C, "S3 context layout");
static_assert(offsetof(S3MineContext, budget) == 0x30, "S3 context layout");
static_assert(offsetof(S3MineContext, status) == 0x34, "S3 context layout");
static_assert(offsetof(S3MineContext, c80) == 0x38, "S3 context layout");
static_assert(offsetof(S3MineContext, c640) == 0x3C, "S3 context layout");
static_assert(offsetof(S3MineContext, c256) == 0x40, "S3 context layout");
static_assert(sizeof(S3MineContext) == 0x44, "S3 context layout");

extern "C" void helios_s3_mine(S3MineContext* ctx, uint32_t shaBase);

constexpr uint32_t S3_SHA256_INITIAL_STATE[8] = {
    0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
    0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};

constexpr uint32_t S3_SHA256_ROUND_CONSTANTS[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b,
    0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
    0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7,
    0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
    0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152,
    0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
    0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819,
    0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
    0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f,
    0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

std::atomic<bool> hardwareReady{false};
std::atomic<const char*> lastFault{"NONE"};
std::atomic<const char*> lastFallback{"NONE"};
std::atomic<const char*> lastSelfTestFailure{"NONE"};
std::atomic<const char*> referenceValidation{"NOT TESTED"};
std::atomic<uint32_t> detectedChipRevision{0};
std::atomic<uint32_t> recoveryCount{0};
std::atomic<uint32_t> candidateHealthHits{0};
std::atomic<uint32_t> candidateHealthFailures{0};

inline uint32_t s3Rotr(uint32_t value, uint8_t count) {
  return (value >> count) | (value << (32 - count));
}

// Independent software SHA-256 block compression used for boot self-tests
// and as the reference for candidate checks.
__attribute__((optimize("O3"))) void s3SoftCompress(uint32_t state[8],
                                                    const uint32_t block[16]) {
  uint32_t schedule[64];
  memcpy(schedule, block, 16 * sizeof(uint32_t));
  for (size_t i = 16; i < 64; ++i) {
    const uint32_t s0 = s3Rotr(schedule[i - 15], 7) ^
                        s3Rotr(schedule[i - 15], 18) ^
                        (schedule[i - 15] >> 3);
    const uint32_t s1 = s3Rotr(schedule[i - 2], 17) ^
                        s3Rotr(schedule[i - 2], 19) ^
                        (schedule[i - 2] >> 10);
    schedule[i] = schedule[i - 16] + s0 + schedule[i - 7] + s1;
  }

  uint32_t a = state[0];
  uint32_t b = state[1];
  uint32_t c = state[2];
  uint32_t d = state[3];
  uint32_t e = state[4];
  uint32_t f = state[5];
  uint32_t g = state[6];
  uint32_t h = state[7];
  for (size_t i = 0; i < 64; ++i) {
    const uint32_t sum1 = s3Rotr(e, 6) ^ s3Rotr(e, 11) ^ s3Rotr(e, 25);
    const uint32_t choose = g ^ (e & (f ^ g));
    const uint32_t temp1 =
        h + sum1 + choose + S3_SHA256_ROUND_CONSTANTS[i] + schedule[i];
    const uint32_t sum0 = s3Rotr(a, 2) ^ s3Rotr(a, 13) ^ s3Rotr(a, 22);
    const uint32_t majority = (a & b) | (c & (a | b));
    const uint32_t temp2 = sum0 + majority;
    h = g;
    g = f;
    f = e;
    e = d + temp1;
    d = c;
    c = b;
    b = a;
    a = temp1 + temp2;
  }
  state[0] += a;
  state[1] += b;
  state[2] += c;
  state[3] += d;
  state[4] += e;
  state[5] += f;
  state[6] += g;
  state[7] += h;
}

void s3SoftMidstate(const uint32_t headerTrue[20], uint32_t midstate[8]) {
  memcpy(midstate, S3_SHA256_INITIAL_STATE, 8 * sizeof(uint32_t));
  s3SoftCompress(midstate, headerTrue);
}

void s3SoftSha256d(const uint32_t headerTrue[20], uint32_t nativeNonce,
                   uint8_t output[32]) {
  uint32_t first[8];
  s3SoftMidstate(headerTrue, first);
  uint32_t block[16] = {0};
  block[0] = headerTrue[16];
  block[1] = headerTrue[17];
  block[2] = headerTrue[18];
  block[3] = __builtin_bswap32(nativeNonce);
  block[4] = 0x80000000u;
  block[15] = 640u;
  s3SoftCompress(first, block);

  uint32_t second[8];
  memcpy(second, S3_SHA256_INITIAL_STATE, sizeof(second));
  memset(block, 0, sizeof(block));
  memcpy(block, first, 8 * sizeof(uint32_t));
  block[8] = 0x80000000u;
  block[15] = 256u;
  s3SoftCompress(second, block);
  for (size_t i = 0; i < 8; ++i) {
    const uint32_t word = __builtin_bswap32(second[i]);
    memcpy(output + i * sizeof(word), &word, sizeof(word));
  }
}

inline volatile uint32_t* s3Reg(uint32_t offset) {
  return reinterpret_cast<volatile uint32_t*>(S3_SHA_BASE + offset);
}

void s3HardwareSetup() {
  // The engine is idle whenever we own the hardware lock. Set SHA-256 mode and
  // clear the six zero words that the fast fills rely on.
  for (uint32_t spin = 0; spin < 1000000u; ++spin) {
    if (*s3Reg(S3_REG_BUSY) == 0) break;
  }
  *s3Reg(S3_REG_MODE) = 2u;  // SHA2_256
  for (uint32_t i = 9; i <= 14; ++i) {
    *s3Reg(S3_REG_TEXT + i * 4) = 0;
  }
  __asm__ __volatile__("" ::: "memory");
}

// Raw SHA_H words in memory are the standard big-endian digest byte stream
// (the S3 stores the SHA words byte-swapped internally).
void s3ReadRawDigest(uint8_t output[32]) {
  uint32_t words[8];
  for (size_t i = 0; i < 8; ++i) {
    words[i] = *s3Reg(S3_REG_H + i * 4);
  }
  memcpy(output, words, sizeof(words));
}

void s3PrepareContextFromTrueWords(const uint32_t headerTrue[20],
                                   uint32_t nativeNonce,
                                   S3MineContext& ctx) {
  uint32_t midstate[8];
  s3SoftMidstate(headerTrue, midstate);
  for (size_t i = 0; i < 8; ++i) {
    ctx.mid[i] = __builtin_bswap32(midstate[i]);
  }
  ctx.tail[0] = __builtin_bswap32(headerTrue[16]);
  ctx.tail[1] = __builtin_bswap32(headerTrue[17]);
  ctx.tail[2] = __builtin_bswap32(headerTrue[18]);
  ctx.nonce = nativeNonce;
  ctx.budget = 0;
  ctx.status = 0;
  ctx.c80 = 0x00000080u;
  ctx.c640 = 0x80020000u;
  ctx.c256 = 0x00010000u;
}

// SoloHunterMiner.cpp passes each header word byte-swapped (FIPS word order)
// and the nonce in the same swapped word order. The S3 block registers take
// the raw little-endian header words, and the native nonce counts +1 per hash.
void s3PrepareContext(const uint32_t headerSwapped[20],
                      uint32_t nextNonceSwapped, S3MineContext& ctx) {
  s3PrepareContextFromTrueWords(headerSwapped,
                                __builtin_bswap32(nextNonceSwapped), ctx);
}

void s3BytesToTrueWords(const uint8_t header[80], uint32_t words[20]) {
  for (size_t i = 0; i < 20; ++i) {
    uint32_t raw;
    memcpy(&raw, header + i * 4, sizeof(raw));
    words[i] = __builtin_bswap32(raw);
  }
}

bool s3Fail(const char* reason) {
  lastSelfTestFailure.store(reason);
  return false;
}

bool s3SelfTestLocked() {
  static const uint8_t GENESIS_HEADER[80] = {
      0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3b, 0xa3, 0xed, 0xfd,
      0x7a, 0x7b, 0x12, 0xb2, 0x7a, 0xc7, 0x2c, 0x3e, 0x67, 0x76,
      0x8f, 0x61, 0x7f, 0xc8, 0x1b, 0xc3, 0x88, 0x8a, 0x51, 0x32,
      0x3a, 0x9f, 0xb8, 0xaa, 0x4b, 0x1e, 0x5e, 0x4a, 0x29, 0xab,
      0x5f, 0x49, 0xff, 0xff, 0x00, 0x1d, 0x1d, 0xac, 0x2b, 0x7c};
  static const uint8_t GENESIS_HASH[32] = {
      0x6f, 0xe2, 0x8c, 0x0a, 0xb6, 0xf1, 0xb3, 0x72, 0xc1, 0xa6,
      0xa2, 0x46, 0xae, 0x63, 0xf7, 0x4f, 0x93, 0x1e, 0x83, 0x65,
      0xe1, 0x5a, 0x08, 0x9c, 0x68, 0xd6, 0x19, 0x00, 0x00, 0x00,
      0x00, 0x00};
  static const uint8_t BLOCK_125552_HEADER[80] = {
      0x01, 0x00, 0x00, 0x00, 0x81, 0xcd, 0x02, 0xab, 0x7e, 0x56,
      0x9e, 0x8b, 0xcd, 0x93, 0x17, 0xe2, 0xfe, 0x99, 0xf2, 0xde,
      0x44, 0xd4, 0x9a, 0xb2, 0xb8, 0x85, 0x1b, 0xa4, 0xa3, 0x08,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xe3, 0x20, 0xb6, 0xc2,
      0xff, 0xfc, 0x8d, 0x75, 0x04, 0x23, 0xdb, 0x8b, 0x1e, 0xb9,
      0x42, 0xae, 0x71, 0x0e, 0x95, 0x1e, 0xd7, 0x97, 0xf7, 0xaf,
      0xfc, 0x88, 0x92, 0xb0, 0xf1, 0xfc, 0x12, 0x2b, 0xc7, 0xf5,
      0xd7, 0x4d, 0xf2, 0xb9, 0x44, 0x1a, 0x42, 0xa1, 0x46, 0x95};
  static const uint8_t BLOCK_125552_HASH[32] = {
      0x1d, 0xbd, 0x98, 0x1f, 0xe6, 0x98, 0x57, 0x76, 0xb6, 0x44,
      0xb1, 0x73, 0xa4, 0xd0, 0x38, 0x5d, 0xdc, 0x1a, 0xa2, 0xa8,
      0x29, 0x68, 0x8d, 0x1e, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00};

  uint32_t genesisWords[20];
  s3BytesToTrueWords(GENESIS_HEADER, genesisWords);
  uint8_t softwareHash[32];
  s3SoftSha256d(genesisWords, 0x7c2bac1dU, softwareHash);
  if (memcmp(softwareHash, GENESIS_HASH, sizeof(softwareHash)) != 0) {
    return s3Fail("S3 SOFTWARE REFERENCE");
  }

  // 1. Full-digest checks of the pipelined sequence, one nonce per batch.
  //    This exercises both overlapped TEXT fills with varied data.
  for (uint32_t sample = 0; sample < 16; ++sample) {
    uint32_t headerTrue[20] = {0};
    uint32_t pattern = 0x9E3779B9U ^ (sample * 0x85EBCA6BU);
    for (size_t i = 0; i < 19; ++i) {
      pattern ^= pattern << 13;
      pattern ^= pattern >> 17;
      pattern ^= pattern << 5;
      headerTrue[i] = pattern;
    }
    const uint32_t nonce = sample == 0 ? 0xFFFFFFFFU : (pattern ^ (sample * 0x10001U));
    S3MineContext ctx;
    s3PrepareContextFromTrueWords(headerTrue, nonce, ctx);
    ctx.budget = 1;
    s3HardwareSetup();
    helios_s3_mine(&ctx, S3_SHA_BASE);
    uint8_t hardwareHash[32];
    s3ReadRawDigest(hardwareHash);
    s3SoftSha256d(headerTrue, nonce, softwareHash);
    if (ctx.status == 2) return s3Fail("S3 BUSY TIMEOUT");
    if (memcmp(hardwareHash, softwareHash, sizeof(hardwareHash)) != 0) {
      return s3Fail("S3 PIPELINE DIGEST");
    }
    const bool candidate = softwareHash[30] == 0 && softwareHash[31] == 0;
    if ((ctx.status == 1) != candidate) return s3Fail("S3 FILTER");
    if (ctx.nonce != nonce + 1U || ctx.budget != 0) {
      return s3Fail("S3 NONCE ACCOUNTING");
    }
  }

  // 2. Genesis block known answer through the multi-nonce pipeline.
  constexpr uint32_t GENESIS_NONCE = 0x7c2bac1dU;
  constexpr uint32_t GENESIS_HASHES = 513;
  {
    S3MineContext ctx;
    const uint32_t start = GENESIS_NONCE - (GENESIS_HASHES - 1);
    s3PrepareContextFromTrueWords(genesisWords, start, ctx);
    ctx.budget = GENESIS_HASHES;
    s3HardwareSetup();
    helios_s3_mine(&ctx, S3_SHA_BASE);
    uint8_t hardwareHash[32];
    s3ReadRawDigest(hardwareHash);
    if (ctx.status != 1 || ctx.nonce != GENESIS_NONCE + 1U ||
        ctx.budget != 0) {
      return s3Fail("S3 GENESIS KAT");
    }
    if (memcmp(hardwareHash, GENESIS_HASH, sizeof(hardwareHash)) != 0) {
      return s3Fail("S3 GENESIS DIGEST");
    }
  }

  // 3. Block 125552 known answer (nonce 0x9546a142).
  {
    uint32_t words[20];
    s3BytesToTrueWords(BLOCK_125552_HEADER, words);
    S3MineContext ctx;
    s3PrepareContextFromTrueWords(words, 0x9546a142U, ctx);
    ctx.budget = 1;
    s3HardwareSetup();
    helios_s3_mine(&ctx, S3_SHA_BASE);
    uint8_t hardwareHash[32];
    s3ReadRawDigest(hardwareHash);
    if (ctx.status != 1) return s3Fail("S3 BLOCK KAT");
    if (memcmp(hardwareHash, BLOCK_125552_HASH, sizeof(hardwareHash)) != 0) {
      return s3Fail("S3 BLOCK DIGEST");
    }
  }

  return true;
}

}  // namespace

bool soloHunterSha256GetFailure(SoloHunterSha256Failure&) {
  return false;
}

bool soloHunterSha256Begin() {
  if (hardwareReady.load(std::memory_order_acquire)) return true;
  esp_chip_info_t chip = {};
  esp_chip_info(&chip);
  detectedChipRevision.store(chip.revision);
  esp_sha_acquire_hardware();
  const bool ok = s3SelfTestLocked();
  esp_sha_release_hardware();
  candidateHealthHits.store(0);
  candidateHealthFailures.store(0);
  if (ok) {
    hardwareReady.store(true, std::memory_order_release);
    lastFallback.store("NONE");
    referenceValidation.store("S3 HARDWARE KAT");
    lastSelfTestFailure.store("NONE");
  } else {
    hardwareReady.store(false, std::memory_order_release);
    lastFallback.store("S3 SELF-TEST FAILED");
    referenceValidation.store("S3 SELF-TEST FAILED");
  }
  return ok;
}

bool soloHunterSha256Mine(const uint32_t headerSwapped[20],
                          uint32_t& nextNonceSwapped,
                          uint16_t leadingZeroMask, uint32_t maxHashes,
                          SoloHunterSha256Result& result) {
  if (!hardwareReady.load(std::memory_order_acquire)) return false;
  if (maxHashes == 0) return false;
  // The hot loop filters on the top 16 digest bits. For an unusually easy
  // target that does not require those 16 zero bits, fall back to software
  // in SoloHunterMiner.cpp so no valid share can be skipped.
  if (leadingZeroMask != 0xFFFFU) return false;

  S3MineContext ctx;
  s3PrepareContext(headerSwapped, nextNonceSwapped, ctx);
  result.candidate = false;
  result.candidateConfirmed = true;
  result.hashes = 0;
  uint32_t total = 0;
  bool candidate = false;
  while (total < maxHashes) {
    uint32_t chunk = maxHashes - total;
    if (chunk > S3_CHUNK_NONCES) chunk = S3_CHUNK_NONCES;
    ctx.budget = chunk;
    ctx.status = 0;
    esp_sha_acquire_hardware();
    s3HardwareSetup();
    helios_s3_mine(&ctx, S3_SHA_BASE);
    const uint32_t status = ctx.status;
    if (status == 1) {
      s3ReadRawDigest(result.hash);
      result.nonce = ctx.nonce - 1U;
      result.candidateConfirmed =
          result.hash[30] == 0 && result.hash[31] == 0;
      result.candidate = true;
      candidate = true;
    }
    esp_sha_release_hardware();
    const uint32_t done = chunk - ctx.budget;
    total += done;
    if (status == 2) {
      lastFault.store("S3 SHA BUSY TIMEOUT");
      break;
    }
    if (candidate) break;
  }
  nextNonceSwapped = __builtin_bswap32(ctx.nonce);
  result.hashes = total;
  return total != 0;
}

bool soloHunterSha256FastPathActive() {
  return hardwareReady.load(std::memory_order_acquire);
}

bool soloHunterSha256Recover() {
  recoveryCount.fetch_add(1);
  lastFault.store("CANDIDATE HASH MISMATCH");
  esp_sha_acquire_hardware();
  const bool ok = s3SelfTestLocked();
  esp_sha_release_hardware();
  candidateHealthHits.store(0);
  candidateHealthFailures.store(0);
  if (ok) {
    hardwareReady.store(true, std::memory_order_release);
    lastFallback.store("NONE");
    return true;
  }
  hardwareReady.store(false, std::memory_order_release);
  lastFallback.store("S3 RECOVERY SELF-TEST FAILED");
  return false;
}

bool soloHunterSha256RecordCandidateValidation(bool confirmed) {
  if (!hardwareReady.load(std::memory_order_acquire)) return false;
  const uint32_t failures =
      confirmed ? candidateHealthFailures.load()
                : candidateHealthFailures.fetch_add(1) + 1;
  const uint32_t hits = candidateHealthHits.fetch_add(1) + 1;
  if (hits < S3_CANDIDATE_HEALTH_WINDOW) return false;
  candidateHealthHits.store(0);
  candidateHealthFailures.store(0);
  if (failures < S3_CANDIDATE_FAILURE_LIMIT) return false;
  lastFault.store("PERSISTENT CANDIDATE MISMATCH");
  return true;
}

const char* soloHunterSha256LastFault() {
  return lastFault.load();
}

const char* soloHunterSha256LastFallback() {
  return lastFallback.load();
}

const char* soloHunterSha256LastSelfTestFailure() {
  return lastSelfTestFailure.load();
}

const char* soloHunterSha256Timing() {
  return hardwareReady.load(std::memory_order_acquire) ? "S3 PIPELINED"
                                                       : "SOFTWARE";
}

const char* soloHunterSha256ReferenceValidation() {
  return referenceValidation.load();
}

uint32_t soloHunterSha256ChipRevision() {
  return detectedChipRevision.load();
}

uint32_t soloHunterSha256RecoveryCount() {
  return recoveryCount.load();
}

#else

bool soloHunterSha256GetFailure(SoloHunterSha256Failure&) {
  return false;
}

bool soloHunterSha256Begin() {
  return false;
}

bool soloHunterSha256Mine(const uint32_t[20], uint32_t&, uint16_t, uint32_t,
                          SoloHunterSha256Result&) {
  return false;
}

bool soloHunterSha256FastPathActive() {
  return false;
}

bool soloHunterSha256Recover() {
  return false;
}

bool soloHunterSha256RecordCandidateValidation(bool) {
  return false;
}

const char* soloHunterSha256LastFault() {
  return "HARDWARE SHA UNSUPPORTED";
}

const char* soloHunterSha256LastFallback() {
  return "HARDWARE SHA UNSUPPORTED";
}

const char* soloHunterSha256LastSelfTestFailure() {
  return "NONE";
}

const char* soloHunterSha256Timing() {
  return "SOFTWARE";
}

uint32_t soloHunterSha256ChipRevision() {
  return 0;
}

uint32_t soloHunterSha256RecoveryCount() {
  return 0;
}

const char* soloHunterSha256ReferenceValidation() {
  return "NOT ELIGIBLE";
}

#endif
