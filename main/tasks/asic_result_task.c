#include <lwip/tcpip.h>

#include "system.h"
#include <string.h>
#include <stdlib.h>
#include "esp_log.h"
#include "utils.h"
#include "global_state.h"
#include "mining.h"
#include "stratum_api.h"
#include "stratum_v1_task.h"
#include "stratum_v2_task.h"
#include "sv2_protocol.h"
#include "hashrate_monitor_task.h"
#include "asic.h"
#include "asic_common.h"
#include "freertos/task.h"
#include "scoreboard.h"
#include "self_test.h"
#include "share_submit_task.h"
#include "stratum_watch.h"
#include <inttypes.h>
#include "version_roll.h"
#include "solo45_dup.h"

static const char *TAG = "asic_result";

// ---- tune20: version-rule check -------------------------------------------------
// The chip only reports a nonce whose hash meets its ticket difficulty (256 on the
// Gamma), so a nonce that scores lower here was either a real hardware error or a
// version rebuilt with the wrong rule. When that happens, try the other ways the
// chip could combine its rolled field with the job version (version_roll.h). A
// random version passing the ticket check has odds of about 2^-40, so a match means
// it is the version the chip really hashed. Use it only if the pool can rebuild it
// from the masked field we submit. Counters are logged every 600 nonces (~10 min).
static uint32_t s_vr_total, s_vr_ok, s_vr_none, s_vr_unsendable;
static uint32_t s_vr_alt[SOLO45_VR_ALT_COUNT];
static const char *const s_vr_alt_name[SOLO45_VR_ALT_COUNT] = {"OR", "all-16-bits", "XOR"};

static double solo45_vr_check(GlobalState *gs, const bm_job *job, task_result *r, double diff)
{
    const double pass = (double) gs->DEVICE_CONFIG.family.asic.difficulty * 0.99;
    s_vr_total++;
    if (diff >= pass) {
        s_vr_ok++;
    } else if (r->chip_version_valid && job->version_mask != 0) {
        bool found = false;
        for (int k = 0; k < SOLO45_VR_ALT_COUNT && !found; k++) {
            uint32_t v = solo45_vr_alternate((solo45_vr_alt_t) k, job->version, r->chip_version_field);
            if (v == r->rolled_version) continue;   // same version as already tested: no new hash
            double d = test_nonce_value(job, r->nonce, v);
            if (d < pass) continue;
            found = true;
            if (solo45_vr_pool_can_rebuild(job->version, v, job->version_mask)) {
                uint32_t n = ++s_vr_alt[k];
                if (n <= 8 || (n & 63) == 0) {
                    ESP_LOGW(TAG, "Version rule: nonce %08" PRIx32 " matched the %s rule (version %08" PRIx32
                                  ", replace rule gave %08" PRIx32 ", job %08" PRIx32 " mask %08" PRIx32 "), using it [%lu]",
                             r->nonce, s_vr_alt_name[k], v, r->rolled_version, job->version, job->version_mask,
                             (unsigned long) n);
                }
                r->rolled_version = v;
                diff = d;
            } else {
                uint32_t n = ++s_vr_unsendable;
                if (n <= 8 || (n & 63) == 0) {
                    ESP_LOGE(TAG, "Version rule: nonce %08" PRIx32 " matched the %s rule (version %08" PRIx32
                                  ") but that changes bits outside the pool mask %08" PRIx32 ": cannot submit [%lu]",
                             r->nonce, s_vr_alt_name[k], v, job->version_mask, (unsigned long) n);
                }
            }
        }
        if (!found) s_vr_none++;
    } else {
        s_vr_none++;
    }
    if ((s_vr_total % 600) == 0) {
        ESP_LOGI(TAG, "Version check: %lu nonces | replace rule ok %lu | OR %lu | all-16 %lu | XOR %lu | unsendable %lu | no match (HW error) %lu",
                 (unsigned long) s_vr_total, (unsigned long) s_vr_ok, (unsigned long) s_vr_alt[SOLO45_VR_ALT_OR],
                 (unsigned long) s_vr_alt[SOLO45_VR_ALT_FULL16], (unsigned long) s_vr_alt[SOLO45_VR_ALT_XOR],
                 (unsigned long) s_vr_unsendable, (unsigned long) s_vr_none);
    }
    return diff;
}

static share_submit_item_t *make_submit_item(GlobalState *GLOBAL_STATE, bm_job *active_job,
                                             task_result *asic_result, double nonce_diff,
                                             uint32_t version_bits)
{
    share_submit_item_t *item = calloc(1, sizeof(*item));
    if (!item) {
        return NULL;
    }

    item->nonce_diff = nonce_diff;
    item->network_diff = GLOBAL_STATE->network_nonce_diff;
    item->asic_timestamp_us = asic_result->timestamp_us;
    item->ntime = active_job->ntime;
    item->nonce = asic_result->nonce;
    item->version_bits = version_bits;
    item->rolled_version = asic_result->rolled_version;
    item->jobid = active_job->jobid ? strdup(active_job->jobid) : strdup("");
    item->extranonce2 = active_job->extranonce2 ? strdup(active_job->extranonce2) : strdup("");

    bool high = (item->network_diff > 0 && nonce_diff >= (double)item->network_diff);
    if (!high && active_job->pool_diff > 0 && nonce_diff >= active_job->pool_diff * SHARE_SUBMIT_HIGH_DIFF_MULTIPLIER) {
        high = true;
    }
    item->high_value = high;
    item->retries_left = high ? SHARE_SUBMIT_HIGH_RETRIES : SHARE_SUBMIT_NORMAL_RETRIES;
    item->session = stratum_watch_session(GLOBAL_STATE);

    if (GLOBAL_STATE->stratum_protocol == STRATUM_PROTOCOL_V2) {
        item->is_sv2 = true;
        item->is_sv2_extended = stratum_v2_is_extended_channel(GLOBAL_STATE);
        if (item->is_sv2_extended) {
            sv2_conn_t *conn = GLOBAL_STATE->sv2_conn;
            item->en2_len = conn ? conn->extranonce_size : 0;
            if (item->en2_len > sizeof(item->extranonce_bin)) {
                item->en2_len = sizeof(item->extranonce_bin);
            }
            if (item->en2_len > 0 && item->extranonce2) {
                hex2bin(item->extranonce2, item->extranonce_bin, item->en2_len);
            }
        }
    } else {
        uint16_t active_idx = GLOBAL_STATE->SYSTEM_MODULE.is_using_fallback
                                  ? GLOBAL_STATE->SYSTEM_MODULE.secondary_pool_index
                                  : GLOBAL_STATE->SYSTEM_MODULE.primary_pool_index;
        char *user = GLOBAL_STATE->SYSTEM_MODULE.pools[active_idx].user;
        item->user = user ? strdup(user) : strdup("");
    }

    if (!item->jobid || !item->extranonce2 ||
        (GLOBAL_STATE->stratum_protocol != STRATUM_PROTOCOL_V2 && !item->user)) {
        share_submit_free_item(item);
        return NULL;
    }
    return item;
}

static solo45_dup_ring_t s_dup_ring;   // tune22: only touched by ASIC_result_task

void ASIC_result_task(void *pvParameters)
{
    GlobalState *GLOBAL_STATE = (GlobalState *)pvParameters;

    while (1)
    {
        // Check if ASIC is initialized before trying to process work
        if (!GLOBAL_STATE->ASIC_initalized) {
            vTaskDelay(100 / portTICK_PERIOD_MS);
            continue;
        }

        task_result *asic_result = ASIC_process_work(GLOBAL_STATE);

        if (asic_result == NULL)
        {
            continue;
        }

        if (asic_result->register_type != REGISTER_INVALID) {
            hashrate_monitor_register_read(GLOBAL_STATE, asic_result->register_type, asic_result->asic_nr, asic_result->value, asic_result->timestamp_us);
            continue;
        }

        SYSTEM_flush_note_any_nonce();   // tune12b
        g_solo45_chip_nonces++;          // tune13: the watchdog's "the chip talks" signal
        if (asic_result->asic_nr < SOLO45_MAX_CHIPS) {
            g_solo45_chip_nonces_per[asic_result->asic_nr]++;   // Solo45 Hex: per-chip silent watch
        }
        uint8_t job_id = asic_result->job_id;

        // Snapshot the job while holding the lock. The shared slot
        // (ASIC_TASK_MODULE.active_jobs[job_id]) can be freed and reused by
        // BM1370_send_work() after we unlock; keeping a pointer into it is a
        // use-after-free. The bm_job body is inline and safe to copy by value —
        // deep-copy the two heap-owned strings so the snapshot stays valid.
        // Share submits are queued to share_submit_task and no longer block here.
        pthread_mutex_lock(&GLOBAL_STATE->valid_jobs_lock);
        bool valid = (GLOBAL_STATE->valid_jobs[job_id] != 0) &&
                     (GLOBAL_STATE->ASIC_TASK_MODULE.active_jobs[job_id] != NULL);
        if (!valid)
        {
            pthread_mutex_unlock(&GLOBAL_STATE->valid_jobs_lock);
            // Race: process_work saw the job as valid, then it was invalidated.
            // Count it so droppedBetween stays accurate.
            uint32_t dropped = ++g_solo45_dropped_nonces;
            if ((dropped & 63) == 1) {
                ESP_LOGW(TAG, "Invalid job nonce found, 0x%02X (%lu dropped so far)", job_id, (unsigned long) dropped);
            }
            continue;
        }
        // tune22: count a chip returning the same result twice (measurement only; handled as before)
        if (solo45_dup_check_add(&s_dup_ring, job_id, asic_result->nonce, asic_result->rolled_version)) {
            uint32_t dups = ++g_solo45_dup_nonces;
            if ((dups & 15) == 1) {
                ESP_LOGW(TAG, "Duplicate nonce %08" PRIX32 " ver %08" PRIX32 " job 0x%02X (%lu so far)",
                         asic_result->nonce, asic_result->rolled_version, job_id, (unsigned long) dups);
            }
        }
        bm_job active_job_snapshot = *GLOBAL_STATE->ASIC_TASK_MODULE.active_jobs[job_id];
        active_job_snapshot.jobid = active_job_snapshot.jobid ? strdup(active_job_snapshot.jobid) : NULL;
        active_job_snapshot.extranonce2 = active_job_snapshot.extranonce2 ? strdup(active_job_snapshot.extranonce2) : NULL;
        pthread_mutex_unlock(&GLOBAL_STATE->valid_jobs_lock);
        bm_job *active_job = &active_job_snapshot;
        SYSTEM_flush_note_nonce(active_job->jobid, (int64_t) asic_result->timestamp_us);   // tune12: T2
        // check the nonce difficulty
        double nonce_diff = test_nonce_value(active_job, asic_result->nonce, asic_result->rolled_version);
        nonce_diff = solo45_vr_check(GLOBAL_STATE, active_job, asic_result, nonce_diff);   // tune20

        if (GLOBAL_STATE->SELF_TEST_MODULE.is_active) {
            self_test_record_nonce(GLOBAL_STATE, nonce_diff);
            free(active_job->jobid);
            free(active_job->extranonce2);
            continue;
        }

        // tune19 (upstream #2041, BIP-310): send the whole masked field. The pool rebuilds the version as
        // (job_version & ~mask) | (bits & mask), so the XOR (only the changed bits) broke every share when
        // the template version had a bit inside the mask.
        uint32_t version_bits = solo45_vr_v1_bits(asic_result->rolled_version, active_job->version_mask);
        if (GLOBAL_STATE->network_nonce_diff > 0 && nonce_diff >= (double)GLOBAL_STATE->network_nonce_diff) {
            // tune19: everything needed to rebuild a block by hand if it never reaches the pool
            ESP_LOGE(TAG, "BLOCK CANDIDATE diff %.0f: job %s extranonce1 %s extranonce2 %s ntime %08" PRIx32
                          " nonce %08" PRIx32 " version %08" PRIx32 " bits %08" PRIx32,
                     nonce_diff, active_job->jobid ? active_job->jobid : "?",
                     GLOBAL_STATE->extranonce_str ? GLOBAL_STATE->extranonce_str : "?",
                     active_job->extranonce2 ? active_job->extranonce2 : "?", active_job->ntime,
                     asic_result->nonce, asic_result->rolled_version, version_bits);
        }
        if (nonce_diff >= active_job->pool_diff)
        {
            share_submit_item_t *item = make_submit_item(GLOBAL_STATE, active_job, asic_result,
                                                         nonce_diff, version_bits);
            if (!item) {
                ESP_LOGE(TAG, "Failed to allocate share submit item (job 0x%02X)", job_id);
            } else if (!share_submit_offer(item)) {
                share_submit_free_item(item);
            }
        }

        //log the ASIC response
        ESP_LOGI(TAG, "ID: %s, ASIC nr: %d, Core: %d/%d, ver: %08" PRIX32 " Nonce %08" PRIX32 " diff %.1f of %g.", active_job->jobid, asic_result->asic_nr, asic_result->core_id, asic_result->small_core_id, asic_result->rolled_version, asic_result->nonce, nonce_diff, active_job->pool_diff);

        SYSTEM_notify_found_nonce(GLOBAL_STATE, nonce_diff, active_job->target);

        scoreboard_add(&GLOBAL_STATE->SYSTEM_MODULE.scoreboard, nonce_diff, active_job->jobid, active_job->extranonce2, active_job->ntime, asic_result->nonce, version_bits);

        free(active_job->jobid);
        free(active_job->extranonce2);
    }
}
