#ifndef ASIC_COMMON_H_
#define ASIC_COMMON_H_

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define ASIC_INIT_CORE_REGISTER_DELAY_MS 10

static inline void asic_init_core_register_delay(void)
{
    vTaskDelay(pdMS_TO_TICKS(ASIC_INIT_CORE_REGISTER_DELAY_MS));
}

static const double NONCE_SPACE = 4294967296.0; //  2^32

// tune22: share of a core's half nonce range that the hash counting number (register 0x10) covers.
// Bitmain's own firmware uses 80 % (bm13xx-rs bm13xx-asic/src/hash_counting.rs, checked against S21, S21 Pro
// and S21 XP dumps); ESP-Miner used 100 % (BM1368) or 100 % minus 268 cycles (BM1370). A shorter count only
// moves a core to its next version a little earlier; a longer one lets it run past its range (repeated work).
#define SOLO45_HCN_FRACTION 0.80

// tune22: the BM1366/BM1368/BM1370 fast UART runs at CLKI / (8 x (BT8D + 1)), BT8D = bits 15:8 of register 0x28
// (bm13xx-rs bm13xx-asic/src/register/fast_uart.rs; bm1370/src/lib.rs set_baudrate_next). The reset value
// 0x0130_1A00 (BT8D 26) gives 25 MHz / 216 = 115,741 baud, the chips' 115200. ESP-Miner writes 0x1130_0200
// (BT8D 2): 25 MHz / 24 = 1,041,667 baud, while the ESP32 side was set to 1,000,000 (4.2 % apart).
#define SOLO45_BM13XX_CLKI_HZ 25000000u
static inline uint32_t solo45_bm13xx_uart_baud(uint32_t clki_hz, uint8_t bt8d)
{
    uint32_t div = 8u * ((uint32_t) bt8d + 1u);
    return (clki_hz + div / 2u) / div;
}

typedef enum
{
    REGISTER_INVALID = 0,
    REGISTER_HASHRATE,       // hashrate register (BM1397)
    REGISTER_TOTAL_COUNT,    // total counter (BM1366,BM1368,BM1370)
    REGISTER_DOMAIN_0_COUNT, // domain counters (BM1366,BM1368,BM1370)
    REGISTER_DOMAIN_1_COUNT,
    REGISTER_DOMAIN_2_COUNT,
    REGISTER_DOMAIN_3_COUNT,
    REGISTER_ERROR_COUNT,    // error count register (all)
    REGISTER_PLL_PARAM,      // PLL/clock config readback (BM1370)
} register_type_t;

typedef struct task_result
{
    // -- job result response
    uint8_t job_id;
    uint32_t nonce;
    uint32_t rolled_version;
    // ---- register response
    register_type_t register_type;
    uint8_t asic_nr;
    uint32_t value;
    uint8_t core_id;
    uint8_t small_core_id;
    // tune20: raw 16-bit rolled-version field from the chip (BM1370), for version-rule checks
    uint16_t chip_version_field;
    bool chip_version_valid;
    // ---- timestamp
    uint64_t timestamp_us;
} task_result;

unsigned char _reverse_bits(unsigned char num);
int _largest_power_of_two(int num);
int _next_power_of_two(int num);
void clear_asic_chain_error(void);
const char *get_asic_chain_error(void);
int count_asic_chips(uint16_t asic_count, uint16_t chip_id, int chip_id_response_length);
int count_asic_chips_with_id_alias(uint16_t asic_count, uint16_t chip_id, uint16_t chip_id_alias, int chip_id_response_length);
int find_asic_preamble(const uint8_t *buf, int len);
esp_err_t receive_work(uint8_t * buffer, int buffer_size, uint64_t *out_timestamp_us);
void get_difficulty_mask(double difficulty, uint8_t *job_difficulty_mask);
double calculate_bm_timeout_ms(float frequency_mhz, size_t asic_count, size_t small_cores, size_t cores, size_t version_size, float timeout_percent, double default_time_ms);

// Solo45 tune12c: nonces dropped by a chip driver because their job was no longer valid
extern volatile uint32_t g_solo45_dropped_nonces;
// Solo45 tune13: every nonce read back from the chip(s), and every job written to them
extern volatile uint32_t g_solo45_chip_nonces;
extern volatile uint32_t g_solo45_jobs_sent;
// Solo45 Hex: valid nonces per chip (index = the chip number the driver decodes)
#define SOLO45_MAX_CHIPS 16
extern volatile uint32_t g_solo45_chip_nonces_per[SOLO45_MAX_CHIPS];
// Solo45 tune22: chip link health (see solo45Link in /api/system/info)
extern volatile uint32_t g_solo45_uart_crc_fail;
extern volatile uint32_t g_solo45_uart_resync;
extern volatile uint32_t g_solo45_uart_partial;
extern volatile uint32_t g_solo45_dup_nonces;
extern volatile uint32_t g_solo45_uart_baud;

#endif /* ASIC_COMMON_H_ */
