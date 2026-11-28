#include "stratum_watch.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "global_state.h"

static const char *TAG = "stratum_watch";

static SemaphoreHandle_t s_tx_lock;

void stratum_watch_init(void)
{
    if (!s_tx_lock) {
        s_tx_lock = xSemaphoreCreateMutex();
        if (!s_tx_lock) {
            ESP_LOGE(TAG, "Failed to create stratum tx mutex");
        }
    }
}

void stratum_watch_lock_tx(void)
{
    if (s_tx_lock) {
        xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    }
}

void stratum_watch_unlock_tx(void)
{
    if (s_tx_lock) {
        xSemaphoreGive(s_tx_lock);
    }
}

void stratum_watch_note_rx(GlobalState *gs)
{
    if (!gs) {
        return;
    }
    taskENTER_CRITICAL(&gs->stratum_mux);
    gs->stratum_last_rx_us = (uint64_t)esp_timer_get_time();
    gs->stratum_unanswered_since_us = 0;   // the pool is alive
    taskEXIT_CRITICAL(&gs->stratum_mux);
}

void stratum_watch_note_submit_sent(GlobalState *gs)
{
    if (!gs) {
        return;
    }
    taskENTER_CRITICAL(&gs->stratum_mux);
    if (gs->stratum_unanswered_since_us == 0) {
        // Measure from the first share sent since the pool last said anything.
        gs->stratum_unanswered_since_us = (uint64_t)esp_timer_get_time();
    }
    taskEXIT_CRITICAL(&gs->stratum_mux);
}

void stratum_watch_note_submit_resolved(GlobalState *gs)
{
    (void)gs;   // the reply already went through stratum_watch_note_rx
}

void stratum_watch_request_reconnect(GlobalState *gs, const char *why)
{
    if (!gs) {
        return;
    }
    taskENTER_CRITICAL(&gs->stratum_mux);
    bool already = gs->stratum_reconnect_request;
    gs->stratum_reconnect_request = true;
    taskEXIT_CRITICAL(&gs->stratum_mux);
    if (!already) {
        ESP_LOGW(TAG, "Requesting stratum reconnect: %s", why ? why : "unspecified");
    }
}

void stratum_watch_on_connect(GlobalState *gs)
{
    if (!gs) {
        return;
    }
    taskENTER_CRITICAL(&gs->stratum_mux);
    gs->stratum_reconnect_request = false;
    gs->stratum_unanswered_since_us = 0;
    gs->stratum_last_rx_us = (uint64_t)esp_timer_get_time();
    gs->stratum_session++;
    taskEXIT_CRITICAL(&gs->stratum_mux);
}

void stratum_watch_on_disconnect(GlobalState *gs)
{
    if (!gs) {
        return;
    }
    // Bump the session now, not only when the next socket is up, so shares
    // already in the submit queue become stale immediately and are not retried
    // on a half-closed or soon-to-be-destroyed transport.
    taskENTER_CRITICAL(&gs->stratum_mux);
    gs->stratum_session++;
    gs->stratum_unanswered_since_us = 0;
    taskEXIT_CRITICAL(&gs->stratum_mux);
}

uint32_t stratum_watch_session(GlobalState *gs)
{
    if (!gs) {
        return 0;
    }
    taskENTER_CRITICAL(&gs->stratum_mux);
    uint32_t s = gs->stratum_session;
    taskEXIT_CRITICAL(&gs->stratum_mux);
    return s;
}

bool stratum_watch_should_reconnect(GlobalState *gs)
{
    if (!gs) {
        return false;
    }

    taskENTER_CRITICAL(&gs->stratum_mux);
    bool requested = gs->stratum_reconnect_request;
    uint64_t last_rx = gs->stratum_last_rx_us;
    uint64_t waiting_since = gs->stratum_unanswered_since_us;
    taskEXIT_CRITICAL(&gs->stratum_mux);

    if (requested) {
        return true;
    }
    if (last_rx == 0) {
        return false;
    }

    uint64_t now = (uint64_t)esp_timer_get_time();

    if (waiting_since != 0 && now > waiting_since && now - waiting_since > STRATUM_INFLIGHT_SILENCE_US) {
        ESP_LOGW(TAG, "No pool message for %llu ms since a share was sent",
                 (unsigned long long)((now - waiting_since) / 1000ULL));
        return true;
    }
    uint64_t silent = (now > last_rx) ? (now - last_rx) : 0;
    if (silent > STRATUM_IDLE_SILENCE_US) {
        ESP_LOGW(TAG, "No pool message for %llu ms (idle fallback)",
                 (unsigned long long)(silent / 1000ULL));
        return true;
    }
    return false;
}
