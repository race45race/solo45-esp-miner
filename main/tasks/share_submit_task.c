#include "share_submit_task.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "global_state.h"
#include "stratum_api.h"
#include "stratum_v1_task.h"
#include "stratum_v2_task.h"
#include "stratum_watch.h"

static const char *TAG = "share_submit";

static share_submit_item_t *s_queue[SHARE_SUBMIT_QUEUE_LEN];
static int s_head;
static int s_tail;
static int s_count;
static SemaphoreHandle_t s_mutex;
static SemaphoreHandle_t s_items;
static bool s_ready;

static bool item_is_high_value(const share_submit_item_t *item)
{
    if (!item) {
        return false;
    }
    if (item->network_diff > 0 && item->nonce_diff >= (double)item->network_diff) {
        return true;
    }
    return false;
}

void share_submit_free_item(share_submit_item_t *item)
{
    if (!item) {
        return;
    }
    free(item->jobid);
    free(item->extranonce2);
    free(item->user);
    free(item);
}

static int lowest_value_index_locked(void)
{
    int best = -1;
    double best_diff = 0;
    for (int i = 0; i < s_count; i++) {
        int idx = (s_head + i) % SHARE_SUBMIT_QUEUE_LEN;
        share_submit_item_t *it = s_queue[idx];
        if (!it) {
            continue;
        }
        if (it->high_value) {
            continue;
        }
        if (best < 0 || it->nonce_diff < best_diff) {
            best = idx;
            best_diff = it->nonce_diff;
        }
    }
    return best;
}

static void evict_index_locked(int idx)
{
    if (idx < 0 || s_count <= 0) {
        return;
    }
    share_submit_free_item(s_queue[idx]);
    // Compact: shift items after idx toward the tail hole by walking the ring
    int last = (s_tail + SHARE_SUBMIT_QUEUE_LEN - 1) % SHARE_SUBMIT_QUEUE_LEN;
    int cur = idx;
    while (cur != last) {
        int next = (cur + 1) % SHARE_SUBMIT_QUEUE_LEN;
        s_queue[cur] = s_queue[next];
        cur = next;
    }
    s_queue[last] = NULL;
    s_tail = last;
    s_count--;
}

void share_submit_init(void)
{
    if (s_ready) {
        return;
    }
    memset(s_queue, 0, sizeof(s_queue));
    s_head = s_tail = s_count = 0;
    s_mutex = xSemaphoreCreateMutex();
    s_items = xSemaphoreCreateCounting(SHARE_SUBMIT_QUEUE_LEN, 0);
    s_ready = (s_mutex && s_items);
    if (!s_ready) {
        ESP_LOGE(TAG, "Failed to create submit queue primitives");
    }
}

bool share_submit_offer(share_submit_item_t *item)
{
    if (!item) {
        return false;
    }
    if (!s_ready) {
        return false;
    }

    item->high_value = item->high_value || item_is_high_value(item);
    if (item->retries_left <= 0) {
        item->retries_left = item->high_value ? SHARE_SUBMIT_HIGH_RETRIES : SHARE_SUBMIT_NORMAL_RETRIES;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_count >= SHARE_SUBMIT_QUEUE_LEN) {
        if (item->high_value) {
            int evict = lowest_value_index_locked();
            if (evict >= 0) {
                ESP_LOGW(TAG, "Submit queue full: dropping lower-diff share (diff %.1f) for high-value share",
                         s_queue[evict]->nonce_diff);
                evict_index_locked(evict);
                // The counting semaphore still reflects the evicted item as queued;
                // leave it — the extra token is consumed by a later take that
                // finds the new item. If we don't give an extra, counts stay right
                // because we removed one and are about to add one: take wasn't given
                // for the evicted item's replacement... The evicted item already had
                // a token. Replacing it in place would be cleaner. After evict,
                // count decreased but semaphore is unchanged (token still there).
                // Then we enqueue and would xSemaphoreGive — that would overflow.
                // So after evict, do not Give; the existing token covers the new item.
                s_queue[s_tail] = item;
                s_tail = (s_tail + 1) % SHARE_SUBMIT_QUEUE_LEN;
                s_count++;
                xSemaphoreGive(s_mutex);
                return true;
            }
            ESP_LOGE(TAG, "Submit queue full of high-value shares; dropping oldest");
            evict_index_locked(s_head);
            // same token accounting
            s_queue[s_tail] = item;
            s_tail = (s_tail + 1) % SHARE_SUBMIT_QUEUE_LEN;
            s_count++;
            xSemaphoreGive(s_mutex);
            return true;
        }
        xSemaphoreGive(s_mutex);
        ESP_LOGW(TAG, "Submit queue full, dropping share (diff %.1f)", item->nonce_diff);
        return false;
    }

    s_queue[s_tail] = item;
    s_tail = (s_tail + 1) % SHARE_SUBMIT_QUEUE_LEN;
    s_count++;
    xSemaphoreGive(s_mutex);
    xSemaphoreGive(s_items);
    return true;
}

static share_submit_item_t *dequeue_item(void)
{
    if (xSemaphoreTake(s_items, portMAX_DELAY) != pdTRUE) {
        return NULL;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    share_submit_item_t *item = NULL;
    if (s_count > 0) {
        item = s_queue[s_head];
        s_queue[s_head] = NULL;
        s_head = (s_head + 1) % SHARE_SUBMIT_QUEUE_LEN;
        s_count--;
    }
    xSemaphoreGive(s_mutex);
    return item;
}

// Items waiting behind the one we have already dequeued.
static int share_submit_queued_count(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int n = s_count;
    xSemaphoreGive(s_mutex);
    return n;
}

#define SUBMIT_STALE_SESSION (-1000)   // tune16: share belongs to an earlier connection

static int submit_item(GlobalState *gs, share_submit_item_t *item)
{
    // tune16: a share is only valid on the connection it was made on (job ids,
    // extranonce and SV2 channel are per connection), and only in its own
    // protocol. Never re-send it on a later connection or the other protocol.
    if (item->session != stratum_watch_session(gs) ||
        item->is_sv2 != (gs->stratum_protocol == STRATUM_PROTOCOL_V2)) {
        return SUBMIT_STALE_SESSION;
    }
    // Hold the tx lock across the write so close/destroy cannot free the
    // transport mid-send. Re-check session after taking it: disconnect bumps
    // the session first, then waits for this lock, then destroys.
    stratum_watch_lock_tx();
    if (item->session != stratum_watch_session(gs) ||
        item->is_sv2 != (gs->stratum_protocol == STRATUM_PROTOCOL_V2)) {
        stratum_watch_unlock_tx();
        return SUBMIT_STALE_SESSION;
    }

    int ret;
    if (item->is_sv2) {
        uint32_t sv2_job_id = item->jobid ? (uint32_t)strtoul(item->jobid, NULL, 10) : 0;
        if (item->is_sv2_extended) {
            ret = stratum_v2_submit_share_extended(gs, sv2_job_id, item->nonce, item->ntime,
                                                   item->rolled_version, item->extranonce_bin,
                                                   item->en2_len);
        } else {
            ret = stratum_v2_submit_share(gs, sv2_job_id, item->nonce, item->ntime,
                                          item->rolled_version);
        }
        stratum_watch_unlock_tx();
        return ret;
    }

    taskENTER_CRITICAL(&gs->stratum_mux);
    esp_transport_handle_t transport = gs->transport;
    int uid = gs->send_uid++;
    taskEXIT_CRITICAL(&gs->stratum_mux);

    if (transport == NULL) {
        stratum_watch_unlock_tx();
        return -1;
    }

    // tune19 (upstream #2085): mark the share in flight BEFORE the write. Marked afterwards, a fast reply read
    // by the stratum task in between was followed by this mark, and the watchdog later saw a share "unanswered"
    // for 45 s and reconnected for nothing.
    stratum_watch_note_submit_sent(gs);
    uint64_t sent_time_us = 0;
    ret = STRATUM_V1_submit_share(transport, uid, item->user ? item->user : "",
                                  item->jobid ? item->jobid : "",
                                  item->extranonce2 ? item->extranonce2 : "",
                                  item->ntime, item->nonce, item->version_bits,
                                  &sent_time_us);
    stratum_watch_unlock_tx();
    if (ret >= 0) {
        float process_time = (sent_time_us - item->asic_timestamp_us) / 1000.0f;
        gs->SYSTEM_MODULE.process_time = process_time;
        ESP_LOGI(TAG, "Processing time: %0.1f ms", process_time);
    }
    return ret;
}

static void retry_or_drop(GlobalState *gs, share_submit_item_t *item, const char *why)
{
    item->retries_left--;
    if (item->retries_left > 0) {
        ESP_LOGW(TAG, "Share submit failed (%s), %d retr%s left (diff %.1f%s)",
                 why, item->retries_left, item->retries_left == 1 ? "y" : "ies",
                 item->nonce_diff, item->high_value ? ", high-value" : "");
        // Requeue at the tail so newer shares aren't stuck behind a flapping socket.
        if (!share_submit_offer(item)) {
            share_submit_free_item(item);
        }
        return;
    }
    ESP_LOGE(TAG, "Giving up on share after retries (diff %.1f%s): %s",
             item->nonce_diff, item->high_value ? ", high-value" : "", why);
    share_submit_free_item(item);
}

void share_submit_task(void *pvParameters)
{
    GlobalState *gs = (GlobalState *)pvParameters;
    share_submit_init();

    while (1) {
        share_submit_item_t *item = dequeue_item();
        if (!item) {
            continue;
        }

        int ret = submit_item(gs, item);
        if (ret >= 0) {
            share_submit_free_item(item);
            continue;
        }

        if (ret == SUBMIT_STALE_SESSION) {
            if (item->high_value) {
                ESP_LOGE(TAG, "HIGH-VALUE share (diff %.1f) lost: its connection was replaced before it could be sent",
                         item->nonce_diff);
            } else {
                ESP_LOGW(TAG, "Dropping share from an earlier connection (diff %.1f)", item->nonce_diff);
            }
            share_submit_free_item(item);
            continue;
        }

        ESP_LOGW(TAG, "Unable to write share to socket (ret: %d, errno %d: %s)",
                 ret, errno, strerror(errno));

        if (item->is_sv2) {
            // SV2 frames are encrypted with a running nonce: after a failed
            // write the stream can't be resumed, so reconnect now. The share
            // can't be sent on the new channel.
            if (item->high_value) {
                ESP_LOGE(TAG, "HIGH-VALUE share (diff %.1f) lost: SV2 send failed", item->nonce_diff);
            }
            stratum_watch_request_reconnect(gs, "SV2 share submit failed");
            share_submit_free_item(item);
            continue;
        }

        // tune19: a transport error or a cut-off message means this socket is gone or out of step. Retrying on it
        // only held the queue for up to 12 x 500 ms; the share cannot go out on a new connection either (job id
        // and extranonce1 are per connection), so reconnect now.
        if (ret != STRATUM_V1_SUBMIT_NOT_SENT) {
            if (item->high_value) {
                ESP_LOGE(TAG, "HIGH-VALUE share (diff %.1f) lost: V1 socket broke while sending it", item->nonce_diff);
            }
            stratum_watch_request_reconnect(gs, "V1 share submit failed");
            share_submit_free_item(item);
            continue;
        }

        // V1, nothing sent before the timeout: the stream is still in step, so
        // retry on the SAME connection (a new connection would reject the old
        // job id). Reconnect only once this share's retries are used up.
        // Do not sleep if another share is already queued: a higher-diff share
        // (possibly a block) should go out immediately.
        if (share_submit_queued_count() == 0) {
            int delay_ms = item->high_value ? SHARE_SUBMIT_HIGH_RETRY_DELAY_MS : SHARE_SUBMIT_RETRY_DELAY_MS;
            vTaskDelay(delay_ms / portTICK_PERIOD_MS);
        }
        if (item->retries_left <= 1) {
            stratum_watch_request_reconnect(gs, "share submit failed after retries");
        }
        retry_or_drop(gs, item, "send failed");
    }
}
