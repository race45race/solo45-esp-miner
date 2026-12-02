#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "global_state.h"
#include "nvs_config.h"
#include "vcore.h"
#include "thermal.h"
#include "power.h"
#include "asic.h"
#include "utils.h"
#include "asic_init.h"
#include "asic_reset.h"
#include "driver/uart.h"
#include <string.h>
#include "esp_timer.h"
#include "nvs.h"
#include "cJSON.h"

#define POLL_RATE 100
#define MAX_TEMP 90.0
#define THROTTLE_TEMP 75.0
#define SAFE_TEMP 45.0

#define VOLTAGE_START_THROTTLE 4900
#define VOLTAGE_MIN_THROTTLE 3500
#define VOLTAGE_RANGE (VOLTAGE_START_THROTTLE - VOLTAGE_MIN_THROTTLE)

#define TPS546_THROTTLE_TEMP 105.0
#define TPS546_MAX_TEMP 145.0

#define ASIC_REDUCTION 100.0

// One bad sensor read must not trigger safe mode: the chip has to read hot for this long.
#define ASIC_OVERHEAT_CONFIRM_MS 3000
#define ASIC_OVERHEAT_CONFIRM_POLLS (ASIC_OVERHEAT_CONFIRM_MS / POLL_RATE)

// Solo45 heat throttle. When the auto fan is flat out and the chip is still
// over its target (or the regulator runs hot), run 25 MHz below the set
// frequency, one step at a time; step back up once it has been cool for a
// while. The frequency saved in NVS is never changed, so the user's setting
// comes back by itself. This works well below the 75 C / 105 C safe-mode trips.
#define THROTTLE_STEP_MHZ 25.0f
#define THROTTLE_MAX_STEPS 8                   // at most 200 MHz below the setting
#define THROTTLE_FLOOR_MHZ 400.0f              // never throttle below this
#define THROTTLE_FAN_FULL 95.0f                // fan % that counts as "nothing left"
#define THROTTLE_HOT_MARGIN 1.5f               // chip this far over target = hot
// The auto fan holds the chip at its target by turning down, so "cool" is
// read from the fan: plenty of fan left with the chip at or under target.
#define THROTTLE_COOL_MARGIN 1.0f              // chip at most this far over target...
#define THROTTLE_FAN_EASY 75.0f                // ...with the fan below this = cool
#define THROTTLE_VR_HOT 95.0f                  // regulator hot, whatever the fan does
#define THROTTLE_VR_COOL 85.0f
#define THROTTLE_DOWN_POLLS (45000 / POLL_RATE)  // ~45 s hot before each step down
#define THROTTLE_UP_POLLS (300000 / POLL_RATE)   // 5 min cool before each step up
#define THROTTLE_COOL_DECAY 3                    // a not-quite-cool reading takes 3 off the cool count

static const char * TAG = "power_management";

// tune15: well clear of the cool line, step back up in ~1 min instead of 5.
#define THROTTLE_FAN_FAST 60.0f
#define THROTTLE_FAST_GAIN 5

// tune15 power-sag guard (5 V boards). A weak brick or lead makes the input sag
// as the miner pulls more, until it browns out and restarts. Under solo45SagMv
// for 10 s: run 25 MHz slower (up to 100 MHz); back up after 5 min 40 mV over it.
#define SAG_STEP_MAX 4
#define SAG_DOWN_POLLS (10000 / POLL_RATE)
#define SAG_UP_POLLS (300000 / POLL_RATE)
#define SAG_HYST_MV 40.0f
#define SAG_BOARD_MIN_MV 4000.0f
#define SAG_BOARD_MAX_MV 6000.0f

// tune15 power log: every 5 min (and at most once a minute while the input is
// near the sag line) the last window goes to flash, so after a restart the
// previous boot's last minutes can be read back.
#define PWR_NS "s45pwr"
#define PWR_VER 1
#define PWR_SAVE_S 300
#define PWR_DIP_SAVE_S 60
#define PWR_DIP_MV 30.0f

typedef struct {
    uint8_t ver;
    uint32_t uptime_s;
    uint16_t in_min_mv, in_last_mv;
    float w_max, chip_max, vr_max;
    uint16_t mhz, sag_mhz, throttle_mhz, set_mv;
} pwr_log_t;

static pwr_log_t PREV;
static bool prev_ok;
static uint32_t pwr_saves;
static float in_avg, boot_in_min = 99999.0f, boot_w_max;
static uint32_t boot_in_min_at;
static uint16_t sag_mv_now;

static uint32_t now_s(void) { return (uint32_t) (esp_timer_get_time() / 1000000); }

// Called from the power management task only (its stack is in internal RAM).
static void pwr_save(const pwr_log_t * r)
{
    nvs_handle_t h;
    if (nvs_open(PWR_NS, NVS_READWRITE, &h) != ESP_OK) return;
    esp_err_t e = nvs_set_blob(h, "last", r, sizeof(*r));
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    if (e == ESP_OK) pwr_saves++;
}

static void pwr_load(void)
{
    nvs_handle_t h;
    if (nvs_open(PWR_NS, NVS_READONLY, &h) != ESP_OK) return;
    size_t got = sizeof(PREV);
    prev_ok = nvs_get_blob(h, "last", &PREV, &got) == ESP_OK && got == sizeof(PREV) && PREV.ver == PWR_VER;
    nvs_close(h);
    if (prev_ok) {
        ESP_LOGI(TAG, "Before this boot: up %lu s, lowest input %u mV, max %.1f W, chip %.1f C, %u MHz (sag -%u, heat -%u)",
                 (unsigned long) PREV.uptime_s, PREV.in_min_mv, PREV.w_max, PREV.chip_max, PREV.mhz, PREV.sag_mhz, PREV.throttle_mhz);
    }
}

void POWER_MANAGEMENT_add_json(void * root_v, GlobalState * GLOBAL_STATE)
{
    cJSON * root = (cJSON *) root_v;
    PowerManagementModule * pm = &GLOBAL_STATE->POWER_MANAGEMENT_MODULE;
    cJSON * o = cJSON_AddObjectToObject(root, "solo45Power");
    if (!o) return;
    // Hex 703: the guard only acts on a 5 V input; on the 12 V Hex it never acts, so report it off
    cJSON_AddNumberToObject(o, "sagMv", in_avg > SAG_BOARD_MAX_MV ? 0 : sag_mv_now);
    cJSON_AddNumberToObject(o, "sagMhz", pm->sag_mhz);
    cJSON_AddNumberToObject(o, "inAvgMv", (int) in_avg);
    bool have_min = boot_in_min < 99999.0f;
    cJSON_AddNumberToObject(o, "inMinMv", have_min ? (int) boot_in_min : 0);
    cJSON_AddNumberToObject(o, "inMinAgoS", have_min ? (double) (now_s() - boot_in_min_at) : -1);
    cJSON_AddNumberToObject(o, "wMax", (int) (boot_w_max * 10 + 0.5f) / 10.0);
    cJSON_AddNumberToObject(o, "saves", pwr_saves);
    if (prev_ok) {
        cJSON * p = cJSON_AddObjectToObject(o, "prev");
        if (p) {
            cJSON_AddNumberToObject(p, "uptimeS", PREV.uptime_s);
            cJSON_AddNumberToObject(p, "inMinMv", PREV.in_min_mv);
            cJSON_AddNumberToObject(p, "inLastMv", PREV.in_last_mv);
            cJSON_AddNumberToObject(p, "wMax", (int) (PREV.w_max * 10 + 0.5f) / 10.0);
            cJSON_AddNumberToObject(p, "chipMax", (int) (PREV.chip_max * 10 + 0.5f) / 10.0);
            cJSON_AddNumberToObject(p, "vrMax", (int) (PREV.vr_max * 10 + 0.5f) / 10.0);
            cJSON_AddNumberToObject(p, "mhz", PREV.mhz);
            cJSON_AddNumberToObject(p, "setMv", PREV.set_mv);
            cJSON_AddNumberToObject(p, "sagMhz", PREV.sag_mhz);
            cJSON_AddNumberToObject(p, "throttleMhz", PREV.throttle_mhz);
        }
    }
}

static void mining_stop(GlobalState * GLOBAL_STATE)
{
    ESP_LOGI(TAG, "Stopping mining");

    // Wind frequency down to 50 MHz before cutting power. This also updates
    // the transition tracker so the ramp starts from 50 MHz on next start,
    // rather than the stale pre-reset frequency.
    GLOBAL_STATE->POWER_MANAGEMENT_MODULE.frequency_value = 50;
    GLOBAL_STATE->POWER_MANAGEMENT_MODULE.expected_hashrate = 0;

    ASIC_set_frequency(GLOBAL_STATE);
    ASIC_set_nonce_space(GLOBAL_STATE);

    // Cut ASIC power and hold in reset
    VCORE_set_voltage(GLOBAL_STATE, 0.0f);
    asic_hold_reset_low();

    // Mark uninitialized immediately so tasks stop issuing UART commands
    GLOBAL_STATE->ASIC_initalized = false;

    // Give tasks time to complete any in-progress UART operation
    vTaskDelay(500 / portTICK_PERIOD_MS);

    // Flush any stale data from the UART buffers
    uart_flush(UART_NUM_1);
    vTaskDelay(100 / portTICK_PERIOD_MS);

    ESP_LOGI(TAG, "Mining stopped");
}

static uint8_t mining_start(GlobalState * GLOBAL_STATE)
{
    ESP_LOGI(TAG, "Starting mining");

    // Restore voltage from NVS
    uint16_t voltage = nvs_config_get_u16(NVS_CONFIG_ASIC_VOLTAGE);
    VCORE_set_voltage(GLOBAL_STATE, (double) voltage / 1000.0);

    // Wait for voltage to stabilize before touching the ASIC
    vTaskDelay(500 / portTICK_PERIOD_MS);

    // Clear any accumulated UART garbage before init
    uart_flush(UART_NUM_1);
    vTaskDelay(100 / portTICK_PERIOD_MS);

    POWER_MANAGEMENT_init_frequency(GLOBAL_STATE);
    // Stabilization delay of 2000ms prevents race conditions where tasks are
    // just starting to use the ASIC while power management tries to change frequency
    uint8_t chip_count = asic_initialize(GLOBAL_STATE, ASIC_INIT_RECOVERY, 2000);

    if (chip_count > 0) {
        ESP_LOGI(TAG, "Mining started successfully (%d chip(s))", chip_count);
    } else {
        ESP_LOGE(TAG, "Mining start failed - ASIC not detected");
    }

    return chip_count;
}

static float expected_hashrate(GlobalState * GLOBAL_STATE)
{
    return GLOBAL_STATE->POWER_MANAGEMENT_MODULE.frequency_value * GLOBAL_STATE->DEVICE_CONFIG.family.asic.small_core_count * GLOBAL_STATE->DEVICE_CONFIG.family.asic_count / 1000.0;
}

void POWER_MANAGEMENT_init_frequency(GlobalState * GLOBAL_STATE)
{
    float frequency = nvs_config_get_float(NVS_CONFIG_ASIC_FREQUENCY);

    GLOBAL_STATE->POWER_MANAGEMENT_MODULE.frequency_value = frequency;
    GLOBAL_STATE->POWER_MANAGEMENT_MODULE.actual_frequency = 50.0;
    GLOBAL_STATE->POWER_MANAGEMENT_MODULE.expected_hashrate = expected_hashrate(GLOBAL_STATE);
    
    char expected_hashrate_str[16] = {0};
    suffixString(GLOBAL_STATE->POWER_MANAGEMENT_MODULE.expected_hashrate * 1e6, expected_hashrate_str, sizeof(expected_hashrate_str), 0);
    ESP_LOGI(TAG, "ASIC Frequency: %g MHz, Expected hashrate: %sH/s", frequency, expected_hashrate_str);
}

void POWER_MANAGEMENT_task(void * pvParameters)
{
    ESP_LOGI(TAG, "Starting");

    GlobalState * GLOBAL_STATE = (GlobalState *) pvParameters;

    PowerManagementModule * power_management = &GLOBAL_STATE->POWER_MANAGEMENT_MODULE;
    SystemModule * sys_module = &GLOBAL_STATE->SYSTEM_MODULE;

    POWER_MANAGEMENT_init_frequency(GLOBAL_STATE);
    
    float last_asic_frequency = power_management->frequency_value;

    vTaskDelay(500 / portTICK_PERIOD_MS);
    uint16_t last_core_voltage = 0.0;

    uint16_t last_known_asic_voltage = 0;
    float last_known_asic_frequency = 0.0;
    bool is_paused = false;
    uint16_t asic_overheat_polls = 0;
    uint16_t vr_overheat_polls = 0;

    uint8_t throttle_steps = 0;
    uint16_t throttle_hot_polls = 0;
    uint16_t throttle_cool_polls = 0;
    float throttle_set_frequency = 0.0f; // the NVS frequency the steps were counted from
    power_management->throttle_mhz = 0.0f;

    uint8_t sag_steps = 0;
    uint16_t sag_low_polls = 0;
    uint16_t sag_ok_polls = 0;
    power_management->sag_mhz = 0.0f;
    pwr_load();
    pwr_log_t win = {0};
    float win_in_min = 99999.0f;
    uint32_t last_save = now_s();

    while (1) {
        if (GLOBAL_STATE->SELF_TEST_MODULE.is_finished) {
            ESP_LOGI(TAG, "Stopped");
            vTaskDelete(NULL);
            return;
        }

        power_management->voltage = Power_get_input_voltage(GLOBAL_STATE);
        Power_get_output(GLOBAL_STATE, &power_management->power, &power_management->current);
        power_management->core_voltage = VCORE_get_voltage_mv(GLOBAL_STATE);

        power_management->chip_temp_avg = Thermal_get_chip_temp(GLOBAL_STATE);
        power_management->chip_temp2_avg = Thermal_get_chip_temp2(GLOBAL_STATE);

        power_management->vr_temp = Power_get_vreg_temp(GLOBAL_STATE);

        // ---- Solo45 tune15 power log ----
        {
            float in = power_management->voltage;
            if (in > 1000.0f) {
                in_avg = in_avg > 0 ? in_avg + 0.05f * (in - in_avg) : in;
                if (in < win_in_min) win_in_min = in;
                if (in < boot_in_min) {
                    boot_in_min = in;
                    boot_in_min_at = now_s();
                }
            }
            if (power_management->power > win.w_max) win.w_max = power_management->power;
            if (power_management->power > boot_w_max) boot_w_max = power_management->power;
            float cm = power_management->chip_temp_avg > power_management->chip_temp2_avg
                           ? power_management->chip_temp_avg : power_management->chip_temp2_avg;
            if (cm > win.chip_max) win.chip_max = cm;
            if (power_management->vr_temp > win.vr_max) win.vr_max = power_management->vr_temp;
            uint32_t t = now_s();
            bool dip = sag_mv_now > 0 && win_in_min < sag_mv_now + PWR_DIP_MV && t - last_save >= PWR_DIP_SAVE_S;
            if (t - last_save >= PWR_SAVE_S || dip) {
                win.ver = PWR_VER;
                win.uptime_s = t;
                win.in_min_mv = win_in_min < 99999.0f ? (uint16_t) win_in_min : 0;
                win.in_last_mv = in > 0 ? (uint16_t) in : 0;
                win.mhz = (uint16_t) power_management->frequency_value;
                win.sag_mhz = (uint16_t) power_management->sag_mhz;
                win.throttle_mhz = (uint16_t) power_management->throttle_mhz;
                win.set_mv = nvs_config_get_u16(NVS_CONFIG_ASIC_VOLTAGE);
                pwr_save(&win);
                last_save = t;
                memset(&win, 0, sizeof(win));
                win_in_min = 99999.0f;
            }
        }

        // User pause, hardware fault, or all pools unreachable
        bool wants_stop = sys_module->mining_paused || sys_module->hardware_fault || sys_module->pools_unavailable;
        if (wants_stop && !is_paused) {
            mining_stop(GLOBAL_STATE);
            is_paused = true;
        } else if (!wants_stop && is_paused) {
            mining_start(GLOBAL_STATE);
            // mining_start ran the chip at the full NVS frequency; note that,
            // so a throttle still in force is applied again below.
            last_asic_frequency = power_management->frequency_value;
            is_paused = false;
        }

        // If we've paused or have a hardware fault, skip doing anything else
        if (is_paused || sys_module->hardware_fault) {
            vTaskDelay(POLL_RATE / portTICK_PERIOD_MS);
            continue;
        }

        bool asic_overheat =
            power_management->chip_temp_avg > THROTTLE_TEMP
            || power_management->chip_temp2_avg > THROTTLE_TEMP;

        if (!asic_overheat) {
            if (asic_overheat_polls > 0) {
                ESP_LOGW(TAG, "Ignored a brief high chip reading (%u polls)", asic_overheat_polls);
            }
            asic_overheat_polls = 0;
        } else if (asic_overheat_polls < ASIC_OVERHEAT_CONFIRM_POLLS) {
            asic_overheat_polls++;
        }
        bool asic_overheat_confirmed = asic_overheat_polls >= ASIC_OVERHEAT_CONFIRM_POLLS;

        // Solo45 tune10: the regulator reading has to stay hot as long as the chip
        // reading does. One garbled TPS546 read once put a cool Bitaxe (VR 62 C)
        // into safe mode. The TPS546 still has its own hardware over-temperature cut.
        if (power_management->vr_temp > TPS546_THROTTLE_TEMP) {
            if (vr_overheat_polls < ASIC_OVERHEAT_CONFIRM_POLLS) {
                vr_overheat_polls++;
            }
        } else {
            if (vr_overheat_polls > 0) {
                ESP_LOGW(TAG, "Ignored a brief high VR reading (%u polls)", vr_overheat_polls);
            }
            vr_overheat_polls = 0;
        }
        bool vr_overheat_confirmed = vr_overheat_polls >= ASIC_OVERHEAT_CONFIRM_POLLS;

        if ((vr_overheat_confirmed || asic_overheat_confirmed) && (power_management->frequency_value > 50 || power_management->voltage > 1000)) {
            if (power_management->chip_temp2_avg > 0) {
                ESP_LOGE(TAG, "OVERHEAT! VR: %fC ASIC1: %fC ASIC2: %fC", power_management->vr_temp, power_management->chip_temp_avg, power_management->chip_temp2_avg);
            } else {
                ESP_LOGE(TAG, "OVERHEAT! VR: %fC ASIC: %fC", power_management->vr_temp, power_management->chip_temp_avg);
            }

            asic_overheat_polls = 0;
            vr_overheat_polls = 0;
            last_known_asic_voltage = nvs_config_get_u16(NVS_CONFIG_ASIC_VOLTAGE);
            last_known_asic_frequency = nvs_config_get_float(NVS_CONFIG_ASIC_FREQUENCY);
            nvs_config_set_bool(NVS_CONFIG_AUTO_FAN_SPEED, false);
            nvs_config_set_u16(NVS_CONFIG_MANUAL_FAN_SPEED, 100);
            nvs_config_set_bool(NVS_CONFIG_OVERHEAT_MODE, true);
            ESP_LOGW(TAG, "Entering safe mode due to overheat condition. System operation halted.");
            mining_stop(GLOBAL_STATE);
            
            // Note: ASIC temperature readings are invalid when ASIC is powered down (returns -1)
            // For 600-series boards that use ASIC thermal diode, we rely on VR temp and fixed cooling time
            // For boards with EMC internal temp sensor, readings remain valid
            bool asic_temp_valid = GLOBAL_STATE->DEVICE_CONFIG.emc_internal_temp;
            int cooling_cycles = 0;
            const int MIN_COOLING_CYCLES = 6; // Minimum 30 seconds cooling
            
            while (cooling_cycles < MIN_COOLING_CYCLES || power_management->vr_temp > TPS546_THROTTLE_TEMP - 10) {
                vTaskDelay(5000 / portTICK_PERIOD_MS); // Wait 5 seconds
                cooling_cycles++;
                
                power_management->vr_temp = Power_get_vreg_temp(GLOBAL_STATE);
                
                // Only check ASIC temps if they're valid (not using ASIC thermal diode)
                if (asic_temp_valid) {
                    power_management->chip_temp_avg = Thermal_get_chip_temp(GLOBAL_STATE);
                    power_management->chip_temp2_avg = Thermal_get_chip_temp2(GLOBAL_STATE);
                    ESP_LOGW(TAG, "Safe mode active (cycle %d) - VR: %.1f°C ASIC1: %.1f°C ASIC2: %.1f°C",
                             cooling_cycles, power_management->vr_temp, power_management->chip_temp_avg, power_management->chip_temp2_avg);
                    
                    // Continue if ASIC temps still too high
                    if (power_management->chip_temp_avg >  SAFE_TEMP || power_management->chip_temp2_avg > SAFE_TEMP) {
                        cooling_cycles = 0; // Reset cycle count if still hot
                    }
                } else {
                    // For boards using ASIC thermal diode (600 series), rely on VR temp and time
                    ESP_LOGW(TAG, "Safe mode active (cycle %d/%d) - VR: %.1f°C (ASIC temps unavailable while powered down)",
                             cooling_cycles, MIN_COOLING_CYCLES, power_management->vr_temp);
                }
            }
            ESP_LOGI(TAG, "Temperature normalized after %d cooling cycles. Reinitializing ASIC...", cooling_cycles);
            
            // Solo45 tune10: come back 100 MHz slower but at the same voltage. Cutting the
            // voltage too (stock behaviour) can drop it below what the chip needs, which
            // stops hash domains; a lower clock at the same voltage is always stable.
            uint16_t reduced_voltage = last_known_asic_voltage;
            float reduced_asic_frequency = last_known_asic_frequency > ASIC_REDUCTION ? last_known_asic_frequency - ASIC_REDUCTION : 400.0;
            
            nvs_config_set_u16(NVS_CONFIG_ASIC_VOLTAGE, reduced_voltage);
            nvs_config_set_float(NVS_CONFIG_ASIC_FREQUENCY, reduced_asic_frequency);
            
            ESP_LOGI(TAG, "Restoring at reduced settings: %umV (was %umV), %.0f MHz (was %.0f MHz)",
                     reduced_voltage, last_known_asic_voltage, reduced_asic_frequency, last_known_asic_frequency);

            uint8_t chip_count = mining_start(GLOBAL_STATE);
            last_asic_frequency = power_management->frequency_value;

            if (chip_count > 0) {
                // Frequency reduction will now be applied by normal power management loop
                nvs_config_set_bool(NVS_CONFIG_OVERHEAT_MODE, false);
                ESP_LOGI(TAG, "Resuming normal operation. Reduced frequency (%.0f MHz) will be applied automatically.", reduced_asic_frequency);
            }
        }

        uint16_t core_voltage = GLOBAL_STATE->SELF_TEST_MODULE.is_active
                                 ? GLOBAL_STATE->DEVICE_CONFIG.family.asic.default_voltage_mv
                                 : nvs_config_get_u16(NVS_CONFIG_ASIC_VOLTAGE);
        float asic_frequency = GLOBAL_STATE->SELF_TEST_MODULE.is_active
                                 ? GLOBAL_STATE-> DEVICE_CONFIG.family.asic.default_frequency_mhz
                                 : nvs_config_get_float(NVS_CONFIG_ASIC_FREQUENCY);

        // ---- Solo45 auto-tuner override (RAM only) ----
        bool tuning = power_management->tune_active && !GLOBAL_STATE->SELF_TEST_MODULE.is_active;
        if (tuning) {
            asic_frequency = power_management->tune_freq;
            core_voltage = power_management->tune_mv;
            throttle_set_frequency = 0.0f; // the throttle starts clean after the tune
        }

        // ---- Solo45 heat throttle ----
        if (tuning) {
            throttle_steps = 0;
            throttle_hot_polls = 0;
            throttle_cool_polls = 0;
        } else if (asic_frequency != throttle_set_frequency) {
            // A new setting (from the user, or the safe-mode reduction) starts clean.
            throttle_set_frequency = asic_frequency;
            throttle_steps = 0;
            throttle_hot_polls = 0;
            throttle_cool_polls = 0;
            sag_steps = 0;
            sag_low_polls = 0;
            sag_ok_polls = 0;
        }
        bool auto_fan = nvs_config_get_bool(NVS_CONFIG_AUTO_FAN_SPEED);
        if (tuning || GLOBAL_STATE->SELF_TEST_MODULE.is_active || !auto_fan) {
            // Tuning, manual fan or self-test: the tuner, the user or the test is in charge.
            if (throttle_steps > 0) {
                ESP_LOGI(TAG, "Heat throttle off (auto fan off or self-test)");
            }
            throttle_steps = 0;
            throttle_hot_polls = 0;
            throttle_cool_polls = 0;
        } else {
            float chip_max = power_management->chip_temp_avg > power_management->chip_temp2_avg
                                 ? power_management->chip_temp_avg
                                 : power_management->chip_temp2_avg;
            float target = (float) nvs_config_get_u16(NVS_CONFIG_TEMP_TARGET);
            bool valid = chip_max > 0;
            bool hot = valid && ((power_management->fan_perc >= THROTTLE_FAN_FULL && chip_max > target + THROTTLE_HOT_MARGIN)
                                 || power_management->vr_temp > THROTTLE_VR_HOT);
            bool cool = valid && chip_max <= target + THROTTLE_COOL_MARGIN
                        && power_management->fan_perc < THROTTLE_FAN_EASY
                        && power_management->vr_temp < THROTTLE_VR_COOL;

            if (hot) {
                throttle_cool_polls = 0;
                if (++throttle_hot_polls >= THROTTLE_DOWN_POLLS) {
                    throttle_hot_polls = 0;
                    float next = asic_frequency - (throttle_steps + sag_steps + 1) * THROTTLE_STEP_MHZ;
                    if (throttle_steps < THROTTLE_MAX_STEPS && next >= THROTTLE_FLOOR_MHZ) {
                        throttle_steps++;
                        ESP_LOGW(TAG, "Heat throttle: %.0f MHz (set %.0f). Chip %.1fC, target %.0fC, fan %.0f%%, VR %.1fC",
                                 next, asic_frequency, chip_max, target, power_management->fan_perc, power_management->vr_temp);
                    }
                }
            } else {
                // A hot spell is not erased by one cool reading near the line.
                if (throttle_hot_polls > 0) {
                    throttle_hot_polls--;
                }
                if (throttle_steps == 0) {
                    throttle_cool_polls = 0;
                } else if (cool) {
                    // tune15: far under the cool line, the clock runs 5x faster (~1 min a step).
                    throttle_cool_polls += power_management->fan_perc < THROTTLE_FAN_FAST ? THROTTLE_FAST_GAIN : 1;
                    if (throttle_cool_polls >= THROTTLE_UP_POLLS) {
                        throttle_cool_polls = 0;
                        throttle_steps--;
                        ESP_LOGI(TAG, "Heat throttle: back up to %.0f MHz (set %.0f). Chip %.1fC, fan %.0f%%",
                                 asic_frequency - throttle_steps * THROTTLE_STEP_MHZ, asic_frequency, chip_max, power_management->fan_perc);
                    }
                } else {
                    // Solo45: a reading just over the cool line (the fan PID wobbles
                    // a few % every second) only takes some time off the clock. The
                    // old rule restarted the 5 minutes on any one of 3000 readings,
                    // so a fan resting at 72-74% never let the throttle step up.
                    // Now ~5-8 min of mostly cool readings is enough; a real hot
                    // reading still clears the clock (above).
                    throttle_cool_polls = throttle_cool_polls > THROTTLE_COOL_DECAY
                                              ? throttle_cool_polls - THROTTLE_COOL_DECAY
                                              : 0;
                }
            }
        }
        // ---- Solo45 tune15 power-sag guard ----
        sag_mv_now = nvs_config_get_u16(NVS_CONFIG_SOLO45_SAG_MV);
        bool five_volt = in_avg > SAG_BOARD_MIN_MV && in_avg < SAG_BOARD_MAX_MV;
        if (tuning || GLOBAL_STATE->SELF_TEST_MODULE.is_active || sag_mv_now == 0 || !five_volt) {
            if (sag_steps > 0) {
                ESP_LOGI(TAG, "Power-sag guard off (tuning, self-test or switched off)");
            }
            sag_steps = 0;
            sag_low_polls = 0;
            sag_ok_polls = 0;
        } else if (in_avg < sag_mv_now) {
            sag_ok_polls = 0;
            if (++sag_low_polls >= SAG_DOWN_POLLS) {
                sag_low_polls = 0;
                float next = asic_frequency - (throttle_steps + sag_steps + 1) * THROTTLE_STEP_MHZ;
                if (sag_steps < SAG_STEP_MAX && next >= THROTTLE_FLOOR_MHZ) {
                    sag_steps++;
                    ESP_LOGW(TAG, "Power sag: input %.0f mV under %u mV for 10 s, %.0f MHz (set %.0f), %.1f W",
                             in_avg, sag_mv_now, next, asic_frequency, power_management->power);
                }
            }
        } else {
            if (sag_low_polls > 0) {
                sag_low_polls--;
            }
            if (sag_steps == 0) {
                sag_ok_polls = 0;
            } else if (in_avg >= sag_mv_now + SAG_HYST_MV) {
                if (++sag_ok_polls >= SAG_UP_POLLS) {
                    sag_ok_polls = 0;
                    sag_steps--;
                    ESP_LOGI(TAG, "Power sag: back up 25 MHz (sag -%u MHz now), input %.0f mV",
                             (unsigned) (sag_steps * THROTTLE_STEP_MHZ), in_avg);
                }
            } else {
                sag_ok_polls = sag_ok_polls > THROTTLE_COOL_DECAY ? sag_ok_polls - THROTTLE_COOL_DECAY : 0;
            }
        }
        power_management->sag_mhz = sag_steps * THROTTLE_STEP_MHZ;

        power_management->throttle_mhz = throttle_steps * THROTTLE_STEP_MHZ;
        asic_frequency -= power_management->throttle_mhz + power_management->sag_mhz;
        // ---- end heat throttle ----

        if (core_voltage != last_core_voltage) {
            ESP_LOGI(TAG, "setting new vcore voltage to %umV", core_voltage);
            VCORE_set_voltage(GLOBAL_STATE, (double) core_voltage / 1000.0);
            last_core_voltage = core_voltage;
        }

        if (asic_frequency != last_asic_frequency) {
            ESP_LOGI(TAG, "New ASIC frequency requested: %g MHz (current: %g MHz)", asic_frequency, last_asic_frequency);
            
            power_management->frequency_value = asic_frequency;
            power_management->expected_hashrate = expected_hashrate(GLOBAL_STATE);

            // tune22: going up, shorten the hash counting number first (see ASIC_set_nonce_space_for_frequency)
            if (asic_frequency > power_management->actual_frequency) {
                ASIC_set_nonce_space_for_frequency(GLOBAL_STATE, asic_frequency);
            }
            ASIC_set_frequency(GLOBAL_STATE);
            ASIC_set_nonce_space(GLOBAL_STATE);
            
            last_asic_frequency = asic_frequency;
        }

        // Check for changing of overheat mode
        bool new_overheat_mode = nvs_config_get_bool(NVS_CONFIG_OVERHEAT_MODE);
        
        if (new_overheat_mode != sys_module->overheat_mode) {
            sys_module->overheat_mode = new_overheat_mode;
            ESP_LOGI(TAG, "Overheat mode updated to: %d", sys_module->overheat_mode);
        }

        VCORE_check_fault(GLOBAL_STATE);

        // looper:
        vTaskDelay(POLL_RATE / portTICK_PERIOD_MS);
    }
}
