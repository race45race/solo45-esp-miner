#ifndef SOLO45_DUP_H_
#define SOLO45_DUP_H_

// Solo45 tune22: spot a chip returning the same (job, nonce, version) twice. That is what a core running past its
// share of the nonce range looks like (hash counting number too long), and it costs real hashes. Pure C, no
// ESP-IDF dependencies (host-tested). The window only has to cover a few hash counting periods: at difficulty
// 256 a 1.2 TH/s chip returns about one nonce per second, a 6-chip Hex about six.

#include <stdbool.h>
#include <stdint.h>

#define SOLO45_DUP_WINDOW 64

typedef struct {
    uint32_t nonce[SOLO45_DUP_WINDOW];
    uint32_t version[SOLO45_DUP_WINDOW];
    uint8_t job_id[SOLO45_DUP_WINDOW];
    uint8_t used;   // filled entries, up to SOLO45_DUP_WINDOW
    uint8_t head;   // next slot to overwrite
} solo45_dup_ring_t;

// Returns true if this result is already in the window; otherwise adds it and returns false.
static inline bool solo45_dup_check_add(solo45_dup_ring_t *r, uint8_t job_id, uint32_t nonce, uint32_t version)
{
    for (int i = 0; i < r->used; i++) {
        if (r->nonce[i] == nonce && r->version[i] == version && r->job_id[i] == job_id) {
            return true;
        }
    }
    r->nonce[r->head] = nonce;
    r->version[r->head] = version;
    r->job_id[r->head] = job_id;
    r->head = (uint8_t) ((r->head + 1) % SOLO45_DUP_WINDOW);
    if (r->used < SOLO45_DUP_WINDOW) {
        r->used++;
    }
    return false;
}

#endif /* SOLO45_DUP_H_ */
