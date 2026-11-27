#include "stratum_watch.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "global_state.h"

static const char *TAG = "stratum_watch";

void stratum_watch_note_rx(GlobalState *gs)
{
    if (!gs) {
        return;
    }
    taskENTER_CRITICAL(&gs->stratum_mux);
    gs->stratum_last_rx_us = (uint64_t)esp_timer_get_time();
    taskEXIT_CRITICAL(&gs->stratum_mux);
}

void stratum_watch_note_submit_sent(GlobalState *gs)
{
    if (!gs) {
        return;
    }
    taskENTER_CRITICAL(&gs->stratum_mux);
    if (gs->stratum_inflight_submits < UINT32_MAX) {
        gs->stratum_inflight_submits++;
    }
    taskEXIT_CRITICAL(&gs->stratum_mux);
}

void stratum_watch_note_submit_resolved(GlobalState *gs)
{
    if (!gs) {
        return;
    }
    taskENTER_CRITICAL(&gs->stratum_mux);
    if (gs->stratum_inflight_submits > 0) {
        gs->stratum_inflight_submits--;
    }
    taskEXIT_CRITICAL(&gs->stratum_mux);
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
    gs->stratum_inflight_submits = 0;
    gs->stratum_last_rx_us = (uint64_t)esp_timer_get_time();
    taskEXIT_CRITICAL(&gs->stratum_mux);
}

bool stratum_watch_should_reconnect(GlobalState *gs)
{
    if (!gs) {
        return false;
    }

    taskENTER_CRITICAL(&gs->stratum_mux);
    bool requested = gs->stratum_reconnect_request;
    uint64_t last_rx = gs->stratum_last_rx_us;
    uint32_t inflight = gs->stratum_inflight_submits;
    taskEXIT_CRITICAL(&gs->stratum_mux);

    if (requested) {
        return true;
    }
    if (last_rx == 0) {
        return false;
    }

    uint64_t now = (uint64_t)esp_timer_get_time();
    uint64_t silent = (now > last_rx) ? (now - last_rx) : 0;

    if (inflight > 0 && silent > STRATUM_INFLIGHT_SILENCE_US) {
        ESP_LOGW(TAG, "No pool message for %llu ms with %u share(s) in flight",
                 (unsigned long long)(silent / 1000ULL), (unsigned)inflight);
        return true;
    }
    if (inflight == 0 && silent > STRATUM_IDLE_SILENCE_US) {
        ESP_LOGW(TAG, "No pool message for %llu ms (idle fallback)",
                 (unsigned long long)(silent / 1000ULL));
        return true;
    }
    return false;
}
