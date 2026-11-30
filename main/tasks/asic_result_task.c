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

static const char *TAG = "asic_result";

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
        bm_job active_job_snapshot = *GLOBAL_STATE->ASIC_TASK_MODULE.active_jobs[job_id];
        active_job_snapshot.jobid = active_job_snapshot.jobid ? strdup(active_job_snapshot.jobid) : NULL;
        active_job_snapshot.extranonce2 = active_job_snapshot.extranonce2 ? strdup(active_job_snapshot.extranonce2) : NULL;
        pthread_mutex_unlock(&GLOBAL_STATE->valid_jobs_lock);
        bm_job *active_job = &active_job_snapshot;
        SYSTEM_flush_note_nonce(active_job->jobid, (int64_t) asic_result->timestamp_us);   // tune12: T2
        // check the nonce difficulty
        double nonce_diff = test_nonce_value(active_job, asic_result->nonce, asic_result->rolled_version);

        if (GLOBAL_STATE->SELF_TEST_MODULE.is_active) {
            self_test_record_nonce(GLOBAL_STATE, nonce_diff);
            free(active_job->jobid);
            free(active_job->extranonce2);
            continue;
        }

        // tune19 (upstream #2041, BIP-310): send the whole masked field. The pool rebuilds the version as
        // (job_version & ~mask) | (bits & mask), so the XOR (only the changed bits) broke every share when
        // the template version had a bit inside the mask.
        uint32_t version_bits = asic_result->rolled_version & active_job->version_mask;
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
