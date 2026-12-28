// ESP32-S3 hardware SHA-256d mining loop (typical SHA mode, midstate resume).
//
// The S3 SHA accelerator keeps its working state in separately writable
// SHA_H registers and takes each message block in SHA_TEXT registers. The
// first 64 bytes of the Bitcoin header are constant for one job, so their
// SHA-256 midstate is computed once per batch and written to SHA_H before
// every nonce. Each nonce then needs only two compression blocks:
//   1. CONTINUE: block 2 of the header (tail + nonce + padding).
//   2. START:    the 32-byte first digest + padding (second SHA-256).
//
// SHA_TEXT[9..14] stay zero for the whole batch (the caller zeroes them once
// after acquiring the engine), so both block fills skip those words.
// Register words on the S3 are byte-swapped relative to the FIPS words; the
// C caller converts the inputs and copies the digest bytes straight out of
// SHA_H (raw H words in little-endian memory are the standard digest bytes).
//
// Overlap: the TRM allows writing the next message block while the engine
// computes. After each trigger the loop waits SAMPLE_DELAY cycles (well past
// the 16-word block read) and then stages the next block's text while the
// engine is busy:
//   - during block 2: TEXT[8] = 0x80, TEXT[15] = 256 for the second SHA-256;
//   - during the second SHA-256: the next nonce's block 2 (tail, nonce,
//     padding and length), ready for the next CONTINUE.
// The boot known-answer self-test checks this sequence against a software
// reference before the miner uses it.
//
// The register copies are issued as bursts (all reads, then all writes) so
// the peripheral bus can pipeline them, and the midstate words are loaded
// from local memory in one burst before the SHA_H stores.
//
// void helios_s3_mine(S3MineContext *ctx, uint32_t shaBase)
//   ctx->mid[0..7]  SHA_H-format midstate
//   ctx->tail[0..2] raw little-endian header words 16..18
//   ctx->nonce      in/out native nonce (header bytes 76..79 little-endian)
//   ctx->budget     in/out remaining hashes
//   ctx->status     out: 0 budget done, 1 candidate, 2 busy timeout
// On return with status 1 the engine is idle and SHA_H[0..7] holds the
// candidate's final digest (raw H words).
#include "sdkconfig.h"
#if defined(CONFIG_IDF_TARGET_ESP32S3)

// Context byte offsets (must match S3MineContext in SoloHunterSha256.cpp).
#define C_MID       0x00
#define C_TAIL      0x20
#define C_NONCE     0x2C
#define C_BUDGET    0x30
#define C_STATUS    0x34
#define C_C80       0x38
#define C_C640      0x3C
#define C_C256      0x40

// SHA peripheral offsets from DR_REG_SHA_BASE.
#define R_MODE      0x00
#define R_START     0x10
#define R_CONTINUE  0x14
#define R_BUSY      0x18
#define R_H0        0x40
#define R_TEXT      0x80

// Cycles to wait after a trigger before overwriting SHA_TEXT. The engine
// reads the 16-word block around the trigger; 24 cycles is a safe margin.
#define SAMPLE_DELAY 24

    .section .iram1.helios_s3_mine, "ax"
    .balign 4
    .global helios_s3_mine
    .type   helios_s3_mine, @function
helios_s3_mine:
    entry   a1, 32

    // a2 = ctx, a3 = shaBase, a4 = nonce, a5 = budget.
    l32i    a4, a2, C_NONCE
    l32i    a5, a2, C_BUDGET
    bnez    a5, .Lcold
    movi.n  a12, 0
    s32i    a12, a2, C_STATUS
    s32i    a4, a2, C_NONCE
    s32i    a5, a2, C_BUDGET
    retw.n

.Lcold:
    // H = midstate (one burst of loads, one burst of stores).
    l32i    a6, a2, C_MID + 0
    l32i    a7, a2, C_MID + 4
    l32i    a8, a2, C_MID + 8
    l32i    a9, a2, C_MID + 12
    l32i    a10, a2, C_MID + 16
    l32i    a11, a2, C_MID + 20
    l32i    a12, a2, C_MID + 24
    l32i    a13, a2, C_MID + 28
    s32i    a6, a3, R_H0 + 0
    s32i    a7, a3, R_H0 + 4
    s32i    a8, a3, R_H0 + 8
    s32i    a9, a3, R_H0 + 12
    s32i    a10, a3, R_H0 + 16
    s32i    a11, a3, R_H0 + 20
    s32i    a12, a3, R_H0 + 24
    s32i    a13, a3, R_H0 + 28

    // Block 2 for the first nonce.
    l32i    a6, a2, C_TAIL + 0
    l32i    a7, a2, C_TAIL + 4
    l32i    a8, a2, C_TAIL + 8
    l32i    a9, a2, C_C80
    l32i    a10, a2, C_C640
    movi.n  a11, 0
    s32i    a6, a3, R_TEXT + 0
    s32i    a7, a3, R_TEXT + 4
    s32i    a8, a3, R_TEXT + 8
    s32i    a4, a3, R_TEXT + 12
    s32i    a9, a3, R_TEXT + 16
    s32i    a11, a3, R_TEXT + 20
    s32i    a11, a3, R_TEXT + 24
    s32i    a11, a3, R_TEXT + 28
    s32i    a11, a3, R_TEXT + 32
    s32i    a10, a3, R_TEXT + 60
    movi.n  a14, 1
    s32i    a14, a3, R_CONTINUE
    j       .Lafter_continue

    // ===== Block 2 is running; prepare the second SHA-256 padding =====
.Lafter_continue:
    // Fill trigger latency with independent work before touching TEXT.
    l32i    a6, a2, C_C80
    l32i    a7, a2, C_C256
    .rept SAMPLE_DELAY - 2
    nop.n
    .endr
    s32i    a6, a3, R_TEXT + 32   // TEXT[8] = 0x80
    s32i    a7, a3, R_TEXT + 60   // TEXT[15] = 256 bits

    movi    a15, 1
    slli    a15, a15, 20
.Lwait_a:
    l32i    a14, a3, R_BUSY
    beqz    a14, .Lidle_a
    addi.n  a15, a15, -1
    bnez    a15, .Lwait_a
    j       .Ltimeout
.Lidle_a:

    // ===== Second SHA-256: copy H[0..7] to TEXT[0..7], then START =====
    l32i    a6, a3, R_H0 + 0
    l32i    a7, a3, R_H0 + 4
    l32i    a8, a3, R_H0 + 8
    l32i    a9, a3, R_H0 + 12
    l32i    a10, a3, R_H0 + 16
    l32i    a11, a3, R_H0 + 20
    l32i    a12, a3, R_H0 + 24
    l32i    a13, a3, R_H0 + 28
    s32i    a6, a3, R_TEXT + 0
    s32i    a7, a3, R_TEXT + 4
    s32i    a8, a3, R_TEXT + 8
    s32i    a9, a3, R_TEXT + 12
    s32i    a10, a3, R_TEXT + 16
    s32i    a11, a3, R_TEXT + 20
    s32i    a12, a3, R_TEXT + 24
    s32i    a13, a3, R_TEXT + 28
    movi.n  a14, 1
    s32i    a14, a3, R_START

    // ===== Second SHA-256 is running; stage the next nonce's block 2 =====
    // Fill trigger latency with independent work before touching TEXT.
    addi.n  a4, a4, 1
    addi.n  a5, a5, -1
    l32i    a6, a2, C_TAIL + 0
    l32i    a7, a2, C_TAIL + 4
    l32i    a8, a2, C_TAIL + 8
    l32i    a9, a2, C_C80
    l32i    a10, a2, C_C640
    movi.n  a11, 0
    .rept SAMPLE_DELAY - 8
    nop.n
    .endr
    s32i    a6, a3, R_TEXT + 0
    s32i    a7, a3, R_TEXT + 4
    s32i    a8, a3, R_TEXT + 8
    s32i    a4, a3, R_TEXT + 12
    s32i    a9, a3, R_TEXT + 16
    s32i    a11, a3, R_TEXT + 20
    s32i    a11, a3, R_TEXT + 24
    s32i    a11, a3, R_TEXT + 28
    s32i    a11, a3, R_TEXT + 32
    s32i    a10, a3, R_TEXT + 60
    // Prefetch the midstate while the second SHA-256 runs, so the next
    // nonce's SHA_H stores can start as soon as the digest check passes.
    l32i    a6, a2, C_MID + 0
    l32i    a7, a2, C_MID + 4
    l32i    a8, a2, C_MID + 8
    l32i    a9, a2, C_MID + 12
    l32i    a10, a2, C_MID + 16
    l32i    a11, a2, C_MID + 20
    l32i    a12, a2, C_MID + 24
    l32i    a13, a2, C_MID + 28

    movi    a15, 1
    slli    a15, a15, 20
.Lwait_b:
    l32i    a14, a3, R_BUSY
    beqz    a14, .Lidle_b
    addi.n  a15, a15, -1
    bnez    a15, .Lwait_b
    j       .Ltimeout
.Lidle_b:

    // 16-bit candidate filter on the final digest word (H[7] >> 16 == 0).
    l32i    a14, a3, R_H0 + 28
    extui   a14, a14, 16, 16
    beqz    a14, .Lcandidate
    beqz    a5, .Ldone

    // ===== Next nonce: restore the midstate and CONTINUE block 2 =====
    // (a6..a13 were prefetched during the second SHA-256.)
    s32i    a6, a3, R_H0 + 0
    s32i    a7, a3, R_H0 + 4
    s32i    a8, a3, R_H0 + 8
    s32i    a9, a3, R_H0 + 12
    s32i    a10, a3, R_H0 + 16
    s32i    a11, a3, R_H0 + 20
    s32i    a12, a3, R_H0 + 24
    s32i    a13, a3, R_H0 + 28
    movi.n  a14, 1
    s32i    a14, a3, R_CONTINUE
    j       .Lafter_continue

.Lcandidate:
    movi.n  a14, 1
    j       .Lexit
.Ldone:
    movi.n  a14, 0
    j       .Lexit
.Ltimeout:
    movi.n  a14, 2
.Lexit:
    s32i    a14, a2, C_STATUS
    s32i    a4,  a2, C_NONCE
    s32i    a5,  a2, C_BUDGET
    retw.n
    .size   helios_s3_mine, . - helios_s3_mine

#endif
