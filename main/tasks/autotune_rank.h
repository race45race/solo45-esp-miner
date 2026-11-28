#ifndef SOLO45_AUTOTUNE_RANK_H_
#define SOLO45_AUTOTUNE_RANK_H_

// Solo45 tune18: rank tuner points by the hashrate that can actually find a
// block, not the raw hash-counter rate.
//
// The chip's total counter includes work from cores that are returning wrong
// results; the error counter is read beside it and the firmware reports the
// ratio as error_percentage. A hash from a faulting core cannot be trusted to
// find a valid block, so "good" hashrate is approximately
//     ghs * (1 - err% / 100).
// This is an estimate: it assumes errors are spread evenly over the work.
//
// Pure functions, no ESP-IDF dependencies, so they are host-testable.

#include <stdbool.h>

static inline float solo45_good_ghs(float ghs, float err_pct)
{
    if (!(ghs > 0.0f)) return 0.0f;
    if (!(err_pct > 0.0f)) return ghs;          // also catches NaN
    if (err_pct >= 100.0f) return 0.0f;
    return ghs * (1.0f - err_pct / 100.0f);
}

// Joules per good terahash. Returns a huge number when nothing good is hashed,
// so such a point never wins on efficiency.
static inline float solo45_good_jth(float watts, float ghs, float err_pct)
{
    float good = solo45_good_ghs(ghs, err_pct);
    if (!(good > 0.0f)) return 1e30f;
    return watts / (good / 1000.0f);
}

// Is point q better than point b?
// mode 1 (power/hashrate tune): more good GH/s wins; within +/-0.5% the one
// using less power wins (same tie band the tuner used before tune18).
// other modes (efficiency tune): fewer joules per good TH wins.
static inline bool solo45_tune_better(int mode,
                                      float q_ghs, float q_err, float q_watts,
                                      float b_ghs, float b_err, float b_watts)
{
    if (mode == 1) {
        float q = solo45_good_ghs(q_ghs, q_err);
        float b = solo45_good_ghs(b_ghs, b_err);
        return q > b * 1.005f || (q >= b * 0.995f && q_watts < b_watts);
    }
    return solo45_good_jth(q_watts, q_ghs, q_err) < solo45_good_jth(b_watts, b_ghs, b_err);
}

#endif
