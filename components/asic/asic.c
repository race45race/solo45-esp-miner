#include <string.h>

#include <esp_log.h>

#include "bm1397.h"
#include "bm1366.h"
#include "bm1368.h"
#include "bm1370.h"
#include "bm1373.h"

#include "asic.h"
#include "asic_common.h"
#include "global_state.h"
#include "mining.h"
#include "utils.h"
#include "device_config.h"
#include "frequency_transition_bmXX.h"

static const char *TAG = "asic";

// tune20: the version mask last written to the chip(s). Every BMxxxx_init()
// writes STRATUM_DEFAULT_VERSION_MASK, so a (re)init resets this.
static uint32_t s_chip_version_mask = STRATUM_DEFAULT_VERSION_MASK;
static bool s_chip_version_mask_known = false;

uint8_t ASIC_init(GlobalState * GLOBAL_STATE)
{
    s_chip_version_mask = STRATUM_DEFAULT_VERSION_MASK;
    s_chip_version_mask_known = true;
    ESP_LOGI(TAG, "Initializing %dx %s", GLOBAL_STATE->DEVICE_CONFIG.family.asic_count, GLOBAL_STATE->DEVICE_CONFIG.family.asic.name);
    switch (GLOBAL_STATE->DEVICE_CONFIG.family.asic.id) {
        case BM1397:
            return BM1397_init(GLOBAL_STATE);
        case BM1366:
            return BM1366_init(GLOBAL_STATE);
        case BM1368:
            return BM1368_init(GLOBAL_STATE);
        case BM1370:
            return BM1370_init(GLOBAL_STATE);
        case BM1373:
            return BM1373_init(GLOBAL_STATE);
    }
    ESP_LOGE(TAG, "Unknown ASIC id %d", GLOBAL_STATE->DEVICE_CONFIG.family.asic.id);
    return 0;
}

task_result * ASIC_process_work(GlobalState * GLOBAL_STATE)
{
    switch (GLOBAL_STATE->DEVICE_CONFIG.family.asic.id) {
        case BM1397:
            return BM1397_process_work(GLOBAL_STATE);
        case BM1366:
            return BM1366_process_work(GLOBAL_STATE);
        case BM1368:
            return BM1368_process_work(GLOBAL_STATE);
        case BM1370:
            return BM1370_process_work(GLOBAL_STATE);
        case BM1373:
            return BM1373_process_work(GLOBAL_STATE);
    }
    ESP_LOGE(TAG, "Unknown ASIC id %d — cannot process work", GLOBAL_STATE->DEVICE_CONFIG.family.asic.id);
    return NULL;
}

int ASIC_set_max_baud(GlobalState * GLOBAL_STATE)
{
    switch (GLOBAL_STATE->DEVICE_CONFIG.family.asic.id) {
        case BM1397:
            return BM1397_set_max_baud();
        case BM1366:
            return BM1366_set_max_baud();
        case BM1368:
            return BM1368_set_max_baud();
        case BM1370:
            return BM1370_set_max_baud();
        case BM1373:
            return BM1373_set_max_baud();
    }
    ESP_LOGE(TAG, "Unknown ASIC id %d — cannot set max baud", GLOBAL_STATE->DEVICE_CONFIG.family.asic.id);
    return 0;
}

void ASIC_send_work(GlobalState * GLOBAL_STATE, bm_job * next_job)
{
    g_solo45_jobs_sent++;   // Solo45 tune13: the watchdog's "work is going out" signal
    switch (GLOBAL_STATE->DEVICE_CONFIG.family.asic.id) {
        case BM1397:
            BM1397_send_work(GLOBAL_STATE, next_job);
            break;
        case BM1366:
            BM1366_send_work(GLOBAL_STATE, next_job);
            break;
        case BM1368:
            BM1368_send_work(GLOBAL_STATE, next_job);
            break;
        case BM1370:
            BM1370_send_work(GLOBAL_STATE, next_job);
            break;
        case BM1373:
            BM1373_send_work(GLOBAL_STATE, next_job);
            break;
        default:
            ESP_LOGE(TAG, "Unknown ASIC id %d — cannot send work", GLOBAL_STATE->DEVICE_CONFIG.family.asic.id);
            break;
    }
}

void ASIC_set_version_mask(GlobalState * GLOBAL_STATE, uint32_t mask)
{
    s_chip_version_mask = mask;
    s_chip_version_mask_known = true;
    switch (GLOBAL_STATE->DEVICE_CONFIG.family.asic.id) {
        case BM1397:
            BM1397_set_version_mask(mask);
            break;
        case BM1366:
            BM1366_set_version_mask(mask);
            break;
        case BM1368:
            BM1368_set_version_mask(mask);
            break;
        case BM1370:
            BM1370_set_version_mask(mask);
            break;
        case BM1373:
            BM1373_set_version_mask(mask);
            break;
        default:
            ESP_LOGE(TAG, "Unknown ASIC id %d — cannot set version mask", GLOBAL_STATE->DEVICE_CONFIG.family.asic.id);
            break;
    }
}

// tune20: write the mask only when the job about to be sent needs a different
// one than the chip has. Called right before ASIC_send_work(), so the chip
// always rolls exactly the bits recorded in that job's version_mask.
void ASIC_ensure_version_mask(GlobalState * GLOBAL_STATE, uint32_t mask)
{
    if (s_chip_version_mask_known && s_chip_version_mask == mask) {
        return;
    }
    ESP_LOGI(TAG, "Chip version mask %08lx -> %08lx (rolls %lu bits)",
             (unsigned long) s_chip_version_mask, (unsigned long) mask,
             (unsigned long) __builtin_popcount(mask & BIP320_VERSION_ROLLING_MASK));
    ASIC_set_version_mask(GLOBAL_STATE, mask);
}

void ASIC_set_frequency(GlobalState * GLOBAL_STATE)
{
    switch (GLOBAL_STATE->DEVICE_CONFIG.family.asic.id) {
        case BM1397:
            do_frequency_transition(GLOBAL_STATE, BM1397_send_hash_frequency);
            return;
        case BM1366:
            do_frequency_transition(GLOBAL_STATE, BM1366_send_hash_frequency);
            return;
        case BM1368:
            do_frequency_transition(GLOBAL_STATE, BM1368_send_hash_frequency);
            return;
        case BM1370:
            do_frequency_transition(GLOBAL_STATE, BM1370_send_hash_frequency);
            return;
        case BM1373:
            do_frequency_transition(GLOBAL_STATE, BM1373_send_hash_frequency);
            return;
    }
    ESP_LOGE(TAG, "Unknown ASIC id %d — cannot set frequency", GLOBAL_STATE->DEVICE_CONFIG.family.asic.id);
}

void ASIC_set_nonce_space(GlobalState * GLOBAL_STATE)
{
    ASIC_set_nonce_space_for_frequency(GLOBAL_STATE, GLOBAL_STATE->POWER_MANAGEMENT_MODULE.actual_frequency);
}

// tune22: the hash counting number depends on the clock. Before a ramp UP it is programmed for the new (higher)
// clock, so it is never too long while the clock climbs (too short is harmless).
void ASIC_set_nonce_space_for_frequency(GlobalState * GLOBAL_STATE, float frequency)
{
    float nonce_percent = 1.0;
    int cores = GLOBAL_STATE->DEVICE_CONFIG.family.asic.core_count;
    int asic_count = GLOBAL_STATE->DEVICE_CONFIG.family.asic_count;
    if (frequency <= 0) {
        return;
    }

    switch (GLOBAL_STATE->DEVICE_CONFIG.family.asic.id) {
        case BM1397:
            return;
        case BM1366:
            BM1366_set_nonce_space(nonce_percent, frequency, asic_count, cores);
            return;
        case BM1368:
            BM1368_set_nonce_space(nonce_percent, frequency, asic_count, cores);
            return;
        case BM1370:
            BM1370_set_nonce_space(nonce_percent, frequency, asic_count, cores);
            return;
        case BM1373:
            BM1373_set_nonce_space(nonce_percent, frequency, asic_count, cores);
            return;
    }
    ESP_LOGE(TAG, "Unknown ASIC id %d — cannot set nonce space", GLOBAL_STATE->DEVICE_CONFIG.family.asic.id);
}

double ASIC_get_asic_job_frequency_ms(GlobalState * GLOBAL_STATE)
{
    float freq = GLOBAL_STATE->POWER_MANAGEMENT_MODULE.frequency_value;
    int cores = GLOBAL_STATE->DEVICE_CONFIG.family.asic.core_count;
    int small_cores = GLOBAL_STATE->DEVICE_CONFIG.family.asic.small_core_count;
    int asic_count = GLOBAL_STATE->DEVICE_CONFIG.family.asic_count;
    int asic_default_timeout_divided = GLOBAL_STATE->DEVICE_CONFIG.family.asic.default_asic_timeout / _next_power_of_two(asic_count);

    switch (GLOBAL_STATE->DEVICE_CONFIG.family.asic.id) {
        case BM1397:
            // no version-rolling so same Nonce Space is splitted between Big Cores
            return calculate_bm_timeout_ms(freq, asic_count, small_cores, cores, 4, 1.0, asic_default_timeout_divided);
        case BM1366:
        case BM1368:
        case BM1370:
        case BM1373:
            return asic_default_timeout_divided;
    }
    ESP_LOGE(TAG, "Unknown ASIC id %d — cannot compute job frequency", GLOBAL_STATE->DEVICE_CONFIG.family.asic.id);
    return 500;
}

void ASIC_read_registers(GlobalState * GLOBAL_STATE)
{
    switch (GLOBAL_STATE->DEVICE_CONFIG.family.asic.id) {
        case BM1397:
            BM1397_read_registers(GLOBAL_STATE);
            break;
        case BM1366:
            BM1366_read_registers(GLOBAL_STATE);
            break;
        case BM1368:
            BM1368_read_registers(GLOBAL_STATE);
            break;
        case BM1370:
            BM1370_read_registers(GLOBAL_STATE);
            break;
        case BM1373:
            BM1373_read_registers();
            break;
        default:
            ESP_LOGE(TAG, "Unknown ASIC id %d — cannot read registers", GLOBAL_STATE->DEVICE_CONFIG.family.asic.id);
            break;
    }
}

esp_err_t ASIC_get_domain_measurement(GlobalState * GLOBAL_STATE, uint8_t asic_nr,
                                      uint8_t domain_nr, asic_domain_measurement_t * measurement)
{
    if (GLOBAL_STATE == NULL || measurement == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    HashrateMonitorModule * monitor = &GLOBAL_STATE->HASHRATE_MONITOR_MODULE;
    if (!monitor->is_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    if (asic_nr >= GLOBAL_STATE->DEVICE_CONFIG.family.asic_count ||
        domain_nr >= GLOBAL_STATE->DEVICE_CONFIG.family.asic.hash_domains) {
        return ESP_ERR_INVALID_ARG;
    }

    pthread_mutex_lock(&monitor->lock);
    measurement_t register_measurement = monitor->domain_measurements[asic_nr][domain_nr];
    pthread_mutex_unlock(&monitor->lock);

    float scale = GLOBAL_STATE->DEVICE_CONFIG.family.asic.domain_hashrate_scale;
    if (scale <= 0.0f) {
        scale = 1.0f;
    }

    measurement->time_us = register_measurement.time_us;
    measurement->hashrate = register_measurement.hashrate * scale;
    return ESP_OK;
}
