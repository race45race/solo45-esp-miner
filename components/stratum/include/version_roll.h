#ifndef SOLO45_VERSION_ROLL_H_
#define SOLO45_VERSION_ROLL_H_

// Solo45 tune20: one place for every BIP-320 / BIP-310 version-rolling rule the
// firmware uses. Pure functions with no ESP-IDF dependencies (host-testable).
//
// Chip side (BM1366/68/70): the chip returns a 16-bit rolled field. In the
// block header it occupies version bits 28..13 (field << 13). All other
// version bits come from the job (see Mujina bm13xx REFERENCE.md, "Version").
// The firmware rebuilds the version by REPLACING the job's bits inside the mask
// with that field (tune19, upstream #2041). Checked on silicon 2026-11-30 (BM1370
// Gamma, solo45VrProbe=11 = job version bit 23 set, 20 min): every nonce matched
// the replace rule (2400/2400; OR, all-16, XOR and no-match all 0) and the pool
// accepted every share. If the chip's counter starts at the job's own field, OR
// and replace give the same version, so that case is not told apart; the rule
// used is the one that matched. asic_result_task still tries the other rules
// whenever a nonce fails, so a different chip would still be caught.

#include <stdbool.h>
#include <stdint.h>

#ifndef BIP320_VERSION_ROLLING_MASK
#define BIP320_VERSION_ROLLING_MASK 0x1fffe000U
#endif

// Version the chip hashed, assuming "replace inside the negotiated mask".
static inline uint32_t solo45_vr_reconstruct(uint32_t job_version, uint32_t job_mask, uint16_t chip_field)
{
    uint32_t vmask = job_mask & BIP320_VERSION_ROLLING_MASK;
    return (job_version & ~vmask) | (((uint32_t) chip_field << 13) & vmask);
}

// Other ways the chip could combine its field with the job's version.
typedef enum {
    SOLO45_VR_ALT_OR = 0,      // job | field<<13 (pre-tune19 firmware assumption)
    SOLO45_VR_ALT_FULL16,      // all 16 bits replaced, even outside a narrowed mask
    SOLO45_VR_ALT_XOR,         // job ^ field<<13
    SOLO45_VR_ALT_COUNT
} solo45_vr_alt_t;

static inline uint32_t solo45_vr_alternate(solo45_vr_alt_t kind, uint32_t job_version, uint16_t chip_field)
{
    uint32_t f = (uint32_t) chip_field << 13;
    switch (kind) {
    case SOLO45_VR_ALT_OR:     return job_version | f;
    case SOLO45_VR_ALT_FULL16: return (job_version & ~BIP320_VERSION_ROLLING_MASK) | f;
    case SOLO45_VR_ALT_XOR:    return job_version ^ f;
    default:                   return job_version;
    }
}

// BIP-310 mining.submit 6th parameter: the whole masked field.
// Pool side (BIP-310): nVersion = (job_version & ~mask) | (version_bits & mask).
static inline uint32_t solo45_vr_v1_bits(uint32_t rolled_version, uint32_t mask)
{
    return rolled_version & mask;
}

// Can a pool that sent job_version and granted mask rebuild rolled_version?
// True when nothing outside the mask changed.
static inline bool solo45_vr_pool_can_rebuild(uint32_t job_version, uint32_t rolled_version, uint32_t mask)
{
    return ((rolled_version ^ job_version) & ~mask) == 0;
}

// BIP-310 pool rebuild (for tests and self-checks).
static inline uint32_t solo45_vr_bip310_rebuild(uint32_t job_version, uint32_t version_bits, uint32_t mask)
{
    return (job_version & ~mask) | (version_bits & mask);
}

// Diagnostic probe: index 1..16 -> one version bit 13..28 (0 = off).
static inline uint32_t solo45_vr_probe_bit(uint16_t index)
{
    if (index < 1 || index > 16) return 0;
    return 1u << (12 + index);
}

#endif
