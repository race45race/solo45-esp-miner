#ifndef SHARE_SUBMIT_TASK_H_
#define SHARE_SUBMIT_TASK_H_

#include <stdbool.h>
#include <stdint.h>

typedef struct GlobalState GlobalState;

#define SHARE_SUBMIT_QUEUE_LEN 16
#define SHARE_SUBMIT_NORMAL_RETRIES 3
#define SHARE_SUBMIT_HIGH_RETRIES 12
#define SHARE_SUBMIT_RETRY_DELAY_MS 200
#define SHARE_SUBMIT_HIGH_RETRY_DELAY_MS 500
// A share this many times the pool difficulty, or at/above network difficulty,
// is retried more persistently (possible block).
#define SHARE_SUBMIT_HIGH_DIFF_MULTIPLIER 100.0

typedef struct share_submit_item
{
    bool is_sv2;
    bool is_sv2_extended;
    char *jobid;
    char *extranonce2;
    char *user;
    uint32_t ntime;
    uint32_t nonce;
    uint32_t version_bits;
    uint32_t rolled_version;
    uint8_t extranonce_bin[32];
    uint8_t en2_len;
    double nonce_diff;
    uint64_t network_diff;
    uint64_t asic_timestamp_us;
    int retries_left;
    bool high_value;
    uint32_t session;   // tune16: connection the share was made on (stratum_watch_session)
} share_submit_item_t;

void share_submit_init(void);
void share_submit_task(void *pvParameters);

// Takes ownership of item on success (including heap strings). On failure
// (not initialized / OOM path that didn't take it) the caller must free it.
// Never blocks the ASIC result task for more than a brief moment.
bool share_submit_offer(share_submit_item_t *item);

void share_submit_free_item(share_submit_item_t *item);

#endif // SHARE_SUBMIT_TASK_H_
