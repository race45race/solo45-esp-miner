#include "esp_log.h"
#include "esp_system.h"
#include "system.h"
#include "global_state.h"
#include <lwip/tcpip.h>
#include "stratum_v1_task.h"
#include "stratum_api.h"
#include "stratum_socket.h"
#include "protocol_coordinator.h"
#include "connect.h"
#include "work_queue.h"
#include <esp_sntp.h>
#include "esp_timer.h"
#include "esp_transport.h"
#include <stdbool.h>
#include <string.h>
#include "utils.h"
#include "coinbase_decoder.h"
#include <esp_heap_caps.h>
#include "esp_transport_ssl.h"
#include "freertos/task.h"
#include "stratum_watch.h"

#define MAX_RETRY_ATTEMPTS 3
#define MAX_CRITICAL_RETRY_ATTEMPTS 5
#define MAX_EXTRANONCE_2_LEN 32

#define PORT CONFIG_STRATUM_PORT
#define STRATUM_URL CONFIG_STRATUM_URL
#define STRATUM_TLS CONFIG_STRATUM_TLS
#define STRATUM_CERT CONFIG_STRATUM_CERT

#define FALLBACK_PORT CONFIG_FALLBACK_STRATUM_PORT
#define FALLBACK_STRATUM_URL CONFIG_FALLBACK_STRATUM_URL
#define FALLBACK_STRATUM_TLS CONFIG_FALLBACK_STRATUM_TLS
#define FALLBACK_STRATUM_CERT CONFIG_FALLBACK_STRATUM_CERT

#define STRATUM_PW CONFIG_STRATUM_PW
#define FALLBACK_STRATUM_PW CONFIG_FALLBACK_STRATUM_PW
#define STRATUM_DIFFICULTY CONFIG_STRATUM_DIFFICULTY

#define TRANSPORT_TIMEOUT_MS 5000

#define BUFFER_SIZE 1024
#define MAX_ACTIVE_JOB_IDS 16

static const char *TAG = "stratum_v1_task";

static bool add_active_job_id(char **active_job_ids, int *count, const char *job_id)
{
    for (int i = 0; i < *count; i++) {
        if (active_job_ids[i] && strcmp(active_job_ids[i], job_id) == 0) {
            return false;
        }
    }
    if (*count < MAX_ACTIVE_JOB_IDS) {
        active_job_ids[*count] = strdup(job_id);
        if (active_job_ids[*count]) {
            (*count)++;
        }
    } else {
        free(active_job_ids[0]);
        for (int i = 1; i < MAX_ACTIVE_JOB_IDS; i++) {
            active_job_ids[i - 1] = active_job_ids[i];
        }
        active_job_ids[MAX_ACTIVE_JOB_IDS - 1] = strdup(job_id);
    }
    return true;
}

static void clear_active_job_ids(char **active_job_ids, int *count)
{
    for (int i = 0; i < *count; i++) {
        free(active_job_ids[i]);
        active_job_ids[i] = NULL;
    }
    *count = 0;
}

static StratumApiV1Message stratum_api_v1_message = {};

static int stratum_get_next_uid(GlobalState * GLOBAL_STATE)
{
    taskENTER_CRITICAL(&GLOBAL_STATE->stratum_mux);
    int uid = GLOBAL_STATE->send_uid++;
    taskEXIT_CRITICAL(&GLOBAL_STATE->stratum_mux);
    return uid;
}


static bool v1_recv_should_abort(void *ctx)
{
    return stratum_watch_should_reconnect((GlobalState *)ctx);
}

static void stratum_v1_reset_uid(GlobalState *GLOBAL_STATE)
{
    ESP_LOGI(TAG, "Resetting stratum uid");
    taskENTER_CRITICAL(&GLOBAL_STATE->stratum_mux);
    GLOBAL_STATE->send_uid = 1;
    taskEXIT_CRITICAL(&GLOBAL_STATE->stratum_mux);
}

void stratum_v1_close_connection(GlobalState *GLOBAL_STATE)
{
    ESP_LOGE(TAG, "Shutting down socket and restarting...");
    // Mark queued shares stale before waiting for any in-flight write, then
    // close/destroy only after the submit task has dropped the tx lock.
    stratum_watch_on_disconnect(GLOBAL_STATE);
    taskENTER_CRITICAL(&GLOBAL_STATE->stratum_mux);
    esp_transport_handle_t transport = GLOBAL_STATE->transport;
    GLOBAL_STATE->transport = NULL;
    taskEXIT_CRITICAL(&GLOBAL_STATE->stratum_mux);

    stratum_watch_lock_tx();
    if (transport != NULL) {
        esp_transport_close(transport);
        esp_transport_destroy(transport);
    }
    stratum_watch_unlock_tx();
    SYSTEM_clean_jobs_queue(GLOBAL_STATE);
    vTaskDelay(1000 / portTICK_PERIOD_MS);
}

static void decode_mining_notification(GlobalState * GLOBAL_STATE, const mining_notify *mining_notification)
{
    mining_notification_result_t *result = heap_caps_malloc(sizeof(mining_notification_result_t), MALLOC_CAP_SPIRAM);
    if (!result) {
        ESP_LOGE(TAG, "Failed to allocate result in PSRAM");
        return;
    }
    memset(result, 0, sizeof(mining_notification_result_t));

    uint16_t pool_idx = GLOBAL_STATE->SYSTEM_MODULE.is_using_fallback ? GLOBAL_STATE->SYSTEM_MODULE.secondary_pool_index : GLOBAL_STATE->SYSTEM_MODULE.primary_pool_index;
    const char *user = GLOBAL_STATE->SYSTEM_MODULE.pools[pool_idx].user;
    bool decode_coinbase_tx = GLOBAL_STATE->SYSTEM_MODULE.pools[pool_idx].decode_coinbase_tx;

    if (coinbase_process_notification(mining_notification,
                                     GLOBAL_STATE->extranonce_str,
                                     GLOBAL_STATE->extranonce_2_len,
                                     user,
                                     decode_coinbase_tx,
                                     result) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to process mining notification");
        free(result);
        return;
    }

    // Update network difficulty
    GLOBAL_STATE->network_nonce_diff = (uint64_t) result->network_difficulty;
    suffixString(result->network_difficulty, GLOBAL_STATE->network_diff_string, DIFF_STRING_SIZE, 0);

    // Update block height
    if (result->block_height != GLOBAL_STATE->block_height) {
        ESP_LOGI(TAG, "Block height %d", result->block_height);
        GLOBAL_STATE->block_height = result->block_height;
    }

    // Update block signals (BIP-110, BIP-54, etc.)
    GLOBAL_STATE->block_signals_count = 0;
    if (result->bip54_signaling) {
        strncpy(GLOBAL_STATE->block_signals[GLOBAL_STATE->block_signals_count], "BIP-54", MAX_BLOCK_SIGNAL_LEN - 1);
        GLOBAL_STATE->block_signals[GLOBAL_STATE->block_signals_count][MAX_BLOCK_SIGNAL_LEN - 1] = '\0';
        GLOBAL_STATE->block_signals_count++;
        ESP_LOGI(TAG, "BIP-54 signaling detected");
    }
    if (result->bip110_signaling) {
        strncpy(GLOBAL_STATE->block_signals[GLOBAL_STATE->block_signals_count], "BIP-110", MAX_BLOCK_SIGNAL_LEN - 1);
        GLOBAL_STATE->block_signals[GLOBAL_STATE->block_signals_count][MAX_BLOCK_SIGNAL_LEN - 1] = '\0';
        GLOBAL_STATE->block_signals_count++;
        ESP_LOGI(TAG, "BIP-110 signaling detected");
    }

    // Update scriptsig
    if (result->scriptsig) {
        if (strcmp(result->scriptsig, GLOBAL_STATE->scriptsig) != 0) {
            ESP_LOGI(TAG, "Scriptsig: %s", result->scriptsig);
            strncpy(GLOBAL_STATE->scriptsig, result->scriptsig, sizeof(GLOBAL_STATE->scriptsig) - 1);
            GLOBAL_STATE->scriptsig[sizeof(GLOBAL_STATE->scriptsig) - 1] = '\0';
        }
        free(result->scriptsig);
    }

    // Update coinbase outputs
    // Safety guard: ensure output_count doesn't exceed array capacity
    if (result->output_count > MAX_COINBASE_TX_OUTPUTS) {
        result->output_count = MAX_COINBASE_TX_OUTPUTS;
    }

    GLOBAL_STATE->coinbase_value_total_satoshis = result->total_value_satoshis;
    ESP_LOGI(TAG, "Coinbase outputs: %d, total value: %llu%s", result->output_count, result->total_value_satoshis, result->decode_coinbase_tx ? " sats" : "");

    if (result->output_count != GLOBAL_STATE->coinbase_output_count ||
        memcmp(result->outputs, GLOBAL_STATE->coinbase_outputs, sizeof(coinbase_output_t) * result->output_count) != 0) {

        GLOBAL_STATE->coinbase_output_count = result->output_count;
        memcpy(GLOBAL_STATE->coinbase_outputs, result->outputs, sizeof(coinbase_output_t) * result->output_count);
        GLOBAL_STATE->coinbase_value_user_satoshis = result->user_value_satoshis;
        for (int i = 0; i < result->output_count; i++) {
            if (result->outputs[i].value_satoshis > 0) {
                if (result->outputs[i].is_user_output) {
                    ESP_LOGI(TAG, "  Output %d: %s (%llu sat) (Your payout address)", i, result->outputs[i].address, result->outputs[i].value_satoshis);
                } else {
                    ESP_LOGI(TAG, "  Output %d: %s (%llu sat)", i, result->outputs[i].address, result->outputs[i].value_satoshis);
                }
            } else {
                ESP_LOGI(TAG, "  Output %d: %s", i, result->outputs[i].address);
            }
        }
    }

    free(result);
}

void stratum_v1_task(void *pvParameters)
{
    GlobalState *GLOBAL_STATE = (GlobalState *)pvParameters;

    uint16_t pool_idx = GLOBAL_STATE->SYSTEM_MODULE.is_using_fallback ? GLOBAL_STATE->SYSTEM_MODULE.secondary_pool_index : GLOBAL_STATE->SYSTEM_MODULE.primary_pool_index;
    char *stratum_url = GLOBAL_STATE->SYSTEM_MODULE.pools[pool_idx].url;
    uint16_t port = GLOBAL_STATE->SYSTEM_MODULE.pools[pool_idx].port;

    // Set V1-specific free function for the work queue
    GLOBAL_STATE->stratum_queue.free_fn = (void (*)(void *))STRATUM_V1_free_mining_notify;

    STRATUM_V1_initialize_buffer();
    int retry_attempts = 0;
    int retry_critical_attempts = 0;

    char *active_job_ids[MAX_ACTIVE_JOB_IDS] = {0};
    int active_job_ids_count = 0;

    ESP_LOGI(TAG, "Opening connection to pool: %s:%d", stratum_url, port);
    while (1) {
        // Check if coordinator wants us to shut down
        if (protocol_coordinator_v1_should_shutdown()) {
            ESP_LOGI(TAG, "Coordinator requested shutdown, exiting");
            clear_active_job_ids(active_job_ids, &active_job_ids_count);
            protocol_coordinator_v1_exited();
            vTaskDelete(NULL);
        }

        if (!GLOBAL_STATE->ASIC_initalized) {
            vTaskDelay(1000 / portTICK_PERIOD_MS);
            continue;
        }

        if (!wifi_is_connected()) {
            ESP_LOGI(TAG, "WiFi disconnected, attempting to reconnect...");
            vTaskDelay(10000 / portTICK_PERIOD_MS);
            continue;
        }

        if (retry_attempts >= MAX_RETRY_ATTEMPTS)
        {
            // Notify the coordinator and exit. The coordinator owns the
            // "all pools unreachable" decision, pool swapping, and power-pause
            // recovery — see protocol_coordinator.c.
            ESP_LOGW(TAG, "Max V1 retry attempts reached (%d), notifying coordinator", retry_attempts);
            stratum_v1_close_connection(GLOBAL_STATE);
            clear_active_job_ids(active_job_ids, &active_job_ids_count);
            protocol_coordinator_notify_failure();
            vTaskDelete(NULL);
            return;
        }

        pool_idx = GLOBAL_STATE->SYSTEM_MODULE.is_using_fallback ? GLOBAL_STATE->SYSTEM_MODULE.secondary_pool_index : GLOBAL_STATE->SYSTEM_MODULE.primary_pool_index;
        stratum_url = GLOBAL_STATE->SYSTEM_MODULE.pools[pool_idx].url;
        port = GLOBAL_STATE->SYSTEM_MODULE.pools[pool_idx].port;

        clear_active_job_ids(active_job_ids, &active_job_ids_count);

        stratum_connection_info_t conn_info;
        if (stratum_socket_resolve(stratum_url, port, &conn_info) != ESP_OK) {
            ESP_LOGE(TAG, "Address resolution failed for %s", stratum_url);
            retry_attempts++;
            vTaskDelay(1000 / portTICK_PERIOD_MS);
            continue;
        }

        ESP_LOGI(TAG, "Connecting to: stratum+tcp://%s:%d (%s)", stratum_url, port, conn_info.host_ip);

        tls_mode tls = GLOBAL_STATE->SYSTEM_MODULE.pools[pool_idx].tls;
        char * cert = GLOBAL_STATE->SYSTEM_MODULE.pools[pool_idx].cert;
        retry_critical_attempts = 0;

        GLOBAL_STATE->transport = STRATUM_V1_transport_init(tls, cert);
        // Check if transport was initialized
        if (GLOBAL_STATE->transport == NULL) {
            ESP_LOGE(TAG, "Transport initialization failed.");
            if (++retry_critical_attempts > MAX_CRITICAL_RETRY_ATTEMPTS) {
                ESP_LOGE(TAG, "Max retry attempts reached, restarting...");
                esp_restart();
            }
            retry_attempts++;
            vTaskDelay(5000 / portTICK_PERIOD_MS);
            continue;
        }
        retry_critical_attempts = 0;

        // Use the already-resolved IP to avoid a second DNS lookup inside esp_transport_connect.
        // This prevents long DNS timeouts from blocking the lwIP stack and starving the HTTP server.
        if (tls != DISABLED) {
            esp_transport_ssl_set_common_name(GLOBAL_STATE->transport, stratum_url);
        }
        ESP_LOGI(TAG, "Transport initialized, connecting to %s:%d (%s)", stratum_url, port, conn_info.host_ip);
        esp_err_t ret = esp_transport_connect(GLOBAL_STATE->transport, conn_info.host_ip, port, TRANSPORT_TIMEOUT_MS);
        if (ret != ESP_OK) {
            retry_attempts++;
            ESP_LOGE(TAG, "Transport unable to connect to %s:%d (errno %d). Attempt: %d", stratum_url, port, ret, retry_attempts);
            // close the transport
            esp_transport_close(GLOBAL_STATE->transport);
            esp_transport_destroy(GLOBAL_STATE->transport);
            GLOBAL_STATE->transport = NULL;
            // instead of restarting, retry this every 5 seconds
            vTaskDelay(5000 / portTICK_PERIOD_MS);
            continue;
        }

        stratum_socket_set_options(GLOBAL_STATE->transport);
        stratum_watch_on_connect(GLOBAL_STATE);

        const char *protocol = (conn_info.addr_family == AF_INET6) ? "IPv6" : "IPv4";
        const char *tls_status;

        switch (tls) {
            case DISABLED:     tls_status = ""; break;
            case BUNDLED_CRT:  tls_status = " (TLS)"; break;
            case CUSTOM_CRT:   tls_status = " (TLS Cert)"; break;
            default:           tls_status = ""; break;
        }

        snprintf(GLOBAL_STATE->SYSTEM_MODULE.pool_connection_info,
                 sizeof(GLOBAL_STATE->SYSTEM_MODULE.pool_connection_info),
                 "%s%s", protocol, tls_status);

        stratum_v1_reset_uid(GLOBAL_STATE);
        SYSTEM_clean_jobs_queue(GLOBAL_STATE);

        // tune21: no version rolling until THIS pool grants it. The mask used to survive a reconnect, and the
        // tune19 reset only ran for one reply shape: an error reply to mining.configure arrives as a plain
        // STRATUM_RESULT and {"version-rolling":false} fails to parse, so after a pool switch (or SV2 -> V1
        // failover) the miner kept rolling bits a pool never agreed to. Only an accepted configure (or
        // mining.set_version_mask) sets it again; the chip follows each job's own mask (tune20).
        if (GLOBAL_STATE->version_mask != 0) {
            ESP_LOGI(TAG, "Version mask %08lx cleared until the pool answers mining.configure", GLOBAL_STATE->version_mask);
        }
        GLOBAL_STATE->version_mask = 0;
        GLOBAL_STATE->new_stratum_version_rolling_msg = true;

        ///// Start Stratum Action
        // mining.configure - ID: 1
        // tune21: the connect-time writes also hold the tx lock, like every other write on this socket
        int configure_message_id = stratum_get_next_uid(GLOBAL_STATE);
        stratum_watch_lock_tx();
        STRATUM_V1_configure_version_rolling(GLOBAL_STATE->transport, configure_message_id, &GLOBAL_STATE->version_mask);

        // mining.subscribe - ID: 2
        STRATUM_V1_subscribe(GLOBAL_STATE->transport, stratum_get_next_uid(GLOBAL_STATE), GLOBAL_STATE->DEVICE_CONFIG.family.asic.name);

        char *username = GLOBAL_STATE->SYSTEM_MODULE.pools[pool_idx].user;
        char *password = GLOBAL_STATE->SYSTEM_MODULE.pools[pool_idx].pass;

        int authorize_message_id = stratum_get_next_uid(GLOBAL_STATE);

        //mining.authorize - ID: 3
        STRATUM_V1_authorize(GLOBAL_STATE->transport, authorize_message_id, username, password);
        stratum_watch_unlock_tx();

        while (1) {
            // Check if coordinator wants us to shut down
            if (protocol_coordinator_v1_should_shutdown()) {
                ESP_LOGI(TAG, "Coordinator requested shutdown during recv loop, exiting");
                stratum_v1_close_connection(GLOBAL_STATE);
                clear_active_job_ids(active_job_ids, &active_job_ids_count);
                protocol_coordinator_v1_exited();
                vTaskDelete(NULL);
            }

            if (stratum_watch_should_reconnect(GLOBAL_STATE)) {
                ESP_LOGE(TAG, "Stratum watchdog triggered, reconnecting...");
                retry_attempts++;
                stratum_v1_close_connection(GLOBAL_STATE);
                break;
            }

            char *line = STRATUM_V1_receive_jsonrpc_line_watch(GLOBAL_STATE->transport,
                                                              v1_recv_should_abort,
                                                              GLOBAL_STATE);
            if (!line) {
                ESP_LOGE(TAG, "Failed to receive JSON-RPC line, reconnecting...");
                retry_attempts++;
                stratum_v1_close_connection(GLOBAL_STATE);
                break;
            }

            if (!GLOBAL_STATE->ASIC_initalized) {
                free(line);
                ESP_LOGI(TAG, "Mining paused, disconnecting from pool");
                retry_attempts = 0;
                stratum_v1_close_connection(GLOBAL_STATE);
                break;
            }

            int64_t receive_time_us = esp_timer_get_time();
            stratum_watch_note_rx(GLOBAL_STATE);

            bool reconnect_requested = false;
            if (!STRATUM_V1_parse(&stratum_api_v1_message, line)) {
                ESP_LOGE(TAG, "Failed to parse Stratum message, ignoring");
                STRATUM_V1_reset_message(&stratum_api_v1_message);
                free(line);
                continue;
            }
            free(line);

            switch (stratum_api_v1_message.method) {
                case METHOD_UNKNOWN:
                    // Should never happen
                    break;

                case MINING_NOTIFY:
                    {
                        mining_notify *notify = stratum_api_v1_message.mining_notification;
                        bool is_duplicate = false;
                        if (notify && notify->job_id) {
                            if (notify->clean_jobs) {
                                clear_active_job_ids(active_job_ids, &active_job_ids_count);
                            }
                            is_duplicate = !add_active_job_id(active_job_ids, &active_job_ids_count, notify->job_id);
                        }

                        if (is_duplicate) {
                            ESP_LOGW(TAG, "Ignoring duplicate notify for job %s", notify ? notify->job_id : "unknown");
                        } else {
                            GLOBAL_STATE->SYSTEM_MODULE.work_received++;
                            SYSTEM_notify_new_ntime(GLOBAL_STATE, stratum_api_v1_message.mining_notification->ntime);
                            {
                                const char *ph = stratum_api_v1_message.mining_notification->prev_block_hash;
                                if (ph) SYSTEM_note_prev_hash(GLOBAL_STATE, ph, strlen(ph));
                            }
                            if (stratum_api_v1_message.mining_notification->clean_jobs) {
                                SYSTEM_flush_note_notify(stratum_api_v1_message.mining_notification->job_id, receive_time_us);
                                // A new block: note_prev_hash already dropped the queue
                                // and invalidated the chip's jobs. Like tune15, don't
                                // reset hashrate measurements on every block (that
                                // reset is meant for reconnects).
                                if (!SYSTEM_last_notify_new_block() && GLOBAL_STATE->stratum_queue.count > 0) {
                                    SYSTEM_clear_job_queue_only(GLOBAL_STATE);   // tune12c: keep chip jobs valid
                                }
                            }
                            if (GLOBAL_STATE->stratum_queue.count == QUEUE_SIZE) {
                                mining_notify *next_notify_json_str = (mining_notify *) queue_dequeue(&GLOBAL_STATE->stratum_queue);
                                STRATUM_V1_free_mining_notify(next_notify_json_str);
                            }
                            queue_enqueue(&GLOBAL_STATE->stratum_queue, stratum_api_v1_message.mining_notification);
                            decode_mining_notification(GLOBAL_STATE, stratum_api_v1_message.mining_notification);
                            stratum_api_v1_message.mining_notification = NULL;
                        }
                    }
                    break;

                case MINING_SET_DIFFICULTY:
                    ESP_LOGI(TAG, "Set pool difficulty: %.2f", stratum_api_v1_message.new_difficulty);
                    GLOBAL_STATE->pool_difficulty = stratum_api_v1_message.new_difficulty;
                    GLOBAL_STATE->new_set_mining_difficulty_msg = true;
                    break;

                case MINING_SET_VERSION_MASK:
                    ESP_LOGI(TAG, "Set version mask: %08lx", stratum_api_v1_message.version_mask);
                    GLOBAL_STATE->version_mask = stratum_api_v1_message.version_mask;
                    GLOBAL_STATE->new_stratum_version_rolling_msg = true;
                    break;

                case STRATUM_RESULT_CONFIGURE:
                    if (stratum_api_v1_message.response_success) {
                        ESP_LOGI(TAG, "Configure result accepted, version mask: %08lx", stratum_api_v1_message.version_mask);
                        GLOBAL_STATE->version_mask = stratum_api_v1_message.version_mask;
                        GLOBAL_STATE->new_stratum_version_rolling_msg = true;
                        protocol_coordinator_notify_success();
                    } else {
                        // tune21: the mask was already cleared at connect, so rolling simply stays off
                        ESP_LOGE(TAG, "Configure result rejected: %s", stratum_api_v1_message.error_str);
                        ESP_LOGW(TAG, "Version rolling off for this pool");
                    }
                    break;

                case MINING_SET_EXTRANONCE:
                case STRATUM_RESULT_SUBSCRIBE:
                    // Validate extranonce_2_len to prevent buffer overflow
                    if (stratum_api_v1_message.extranonce_2_len > MAX_EXTRANONCE_2_LEN) {
                        ESP_LOGW(TAG, "Extranonce_2_len %d exceeds maximum %d, clamping to maximum",
                                 stratum_api_v1_message.extranonce_2_len, MAX_EXTRANONCE_2_LEN);
                        stratum_api_v1_message.extranonce_2_len = MAX_EXTRANONCE_2_LEN;
                    }
                    ESP_LOGI(TAG, "Set extranonce: %s, extranonce_2_len: %d", stratum_api_v1_message.extranonce_str, stratum_api_v1_message.extranonce_2_len);
                    {
                        char *old_extranonce_str = GLOBAL_STATE->extranonce_str;
                        GLOBAL_STATE->extranonce_str = stratum_api_v1_message.extranonce_str;
                        stratum_api_v1_message.extranonce_str = NULL;
                        GLOBAL_STATE->extranonce_2_len = stratum_api_v1_message.extranonce_2_len;
                        free(old_extranonce_str);
                        GLOBAL_STATE->reset_extranonce2 = true;
                    }
                    break;

                case MINING_PING:
                    // tune21: hold the tx lock like the share writes (mbedTLS contexts are not thread-safe,
                    // and a split write must not interleave with a share line)
                    stratum_watch_lock_tx();
                    STRATUM_V1_pong(GLOBAL_STATE->transport, stratum_api_v1_message.message_id);
                    stratum_watch_unlock_tx();
                    break;

                case CLIENT_RECONNECT:
                    ESP_LOGE(TAG, "Pool requested client reconnect...");
                    stratum_v1_close_connection(GLOBAL_STATE);
                    reconnect_requested = true;
                    break;

                case CLIENT_SHOW_MESSAGE:
                    break;

                case CLIENT_GET_VERSION:
                    stratum_watch_lock_tx();   // tune21
                    STRATUM_V1_send_version(GLOBAL_STATE->transport, stratum_api_v1_message.message_id);
                    stratum_watch_unlock_tx();
                    break;
                case STRATUM_RESULT:
                    {
                        float response_time_ms = STRATUM_V1_get_response_time_ms(stratum_api_v1_message.message_id, receive_time_us);
                        if (response_time_ms >= 0) {
                            stratum_watch_note_submit_resolved(GLOBAL_STATE);
                            if (stratum_api_v1_message.response_success) {
                                ESP_LOGI(TAG, "message result accepted");
                                ESP_LOGI(TAG, "Stratum response time: %.1f ms", response_time_ms);
                                GLOBAL_STATE->SYSTEM_MODULE.response_time = response_time_ms;
                                SYSTEM_notify_accepted_share(GLOBAL_STATE);
                            } else {
                                ESP_LOGW(TAG, "message result rejected: %s", stratum_api_v1_message.error_str);
                                SYSTEM_notify_rejected_share(GLOBAL_STATE, stratum_api_v1_message.error_str);
                            }
                        } else {
                            // Reset retry attempts after successfully receiving data.
                            retry_attempts = 0;
                            // Tell the coordinator setup succeeded so it clears its
                            // failure counter and pools_unavailable.
                            protocol_coordinator_notify_success();
                            if (stratum_api_v1_message.response_success) {
                                ESP_LOGI(TAG, "setup message accepted");
                                if (stratum_api_v1_message.message_id == authorize_message_id) {
                                    uint16_t difficulty = GLOBAL_STATE->SYSTEM_MODULE.pools[pool_idx].difficulty;
                                    bool extranonce_subscribe = GLOBAL_STATE->SYSTEM_MODULE.pools[pool_idx].extranonce_subscribe;
                                    stratum_watch_lock_tx();   // tune21
                                    if (difficulty > 0) {
                                        STRATUM_V1_suggest_difficulty(GLOBAL_STATE->transport, stratum_get_next_uid(GLOBAL_STATE), difficulty);
                                    }
                                    if (extranonce_subscribe) {
                                        STRATUM_V1_extranonce_subscribe(GLOBAL_STATE->transport, stratum_get_next_uid(GLOBAL_STATE));
                                    }
                                    stratum_watch_unlock_tx();
                                }
                            } else {
                                ESP_LOGE(TAG, "setup message rejected: %s", stratum_api_v1_message.error_str);
                                if (stratum_api_v1_message.message_id == configure_message_id) {
                                    // tune21: an error reply to mining.configure: this pool refuses version rolling
                                    ESP_LOGW(TAG, "Version rolling off for this pool (mining.configure refused)");
                                }
                            }
                        }
                    }
                    break;
            }
            STRATUM_V1_reset_message(&stratum_api_v1_message);
            if (reconnect_requested) {
                break;
            }
        }
    }
    clear_active_job_ids(active_job_ids, &active_job_ids_count);
    vTaskDelete(NULL);
}
