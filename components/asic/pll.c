#include <stdbool.h>
#include <float.h>
#include <math.h>

#include "pll.h"

#include "esp_log.h"

#define EPSILON 0.0001f

static const char * TAG = "pll";

// tune22: shared search. vco_max_mhz == 0 keeps the old behaviour (no VCO limit). Returns false when no
// divider set passed the filters (outputs untouched then).
static bool pll_search(float target_freq, uint16_t fb_divider_min, uint16_t fb_divider_max,
                       float vco_min_mhz, float vco_max_mhz, float vco_max_refdiv1_mhz,
                       uint8_t *fb_divider, uint8_t *refdiv, uint8_t *postdiv1, uint8_t *postdiv2,
                       float *actual_freq)
{
    float best_freq = 0;
    uint8_t best_refdiv = 0, best_fb_divider = 0, best_postdiv1 = 0, best_postdiv2 = 0;
    float min_diff = FLT_MAX;
    float min_vco_freq = FLT_MAX;
    uint16_t min_postdiv = UINT16_MAX;

    for (uint8_t refdiv = 2; refdiv > 0; refdiv--) {
        for (uint8_t postdiv1 = 7; postdiv1 > 0; postdiv1--) {
            for (uint8_t postdiv2 = 7; postdiv2 > 0; postdiv2--) {
                uint16_t divider = refdiv * postdiv1 * postdiv2;
                uint16_t fb_divider = round(target_freq / FREQ_MULT * divider);
                float vco_freq = FREQ_MULT * fb_divider / refdiv;
                bool vco_ok = vco_max_mhz <= 0 ||
                              (vco_freq >= vco_min_mhz && vco_freq <= vco_max_mhz &&
                               (refdiv > 1 || vco_freq <= vco_max_refdiv1_mhz));
                if (postdiv1 > postdiv2 && vco_ok &&
                    fb_divider >= fb_divider_min && fb_divider <= fb_divider_max) {
                    float new_freq = FREQ_MULT * fb_divider / divider;
                    float curr_diff = fabs(target_freq - new_freq);
                    // Prioritize: 
                    // 1. Closest frequency to target
                    // 2. Lowest VCO frequency
                    // 3. Lowest postdiv1 * postdiv2
                    if (curr_diff < min_diff ||
                       (fabs(curr_diff - min_diff) < EPSILON && vco_freq < min_vco_freq) ||
                       (fabs(curr_diff - min_diff) < EPSILON && fabs(vco_freq - min_vco_freq) < EPSILON && postdiv1 * postdiv2 < min_postdiv)) {
                        min_diff = curr_diff;
                        min_vco_freq = vco_freq;
                        min_postdiv = postdiv1 * postdiv2;
                        best_freq = new_freq;
                        best_refdiv = refdiv;
                        best_fb_divider = fb_divider;
                        best_postdiv1 = postdiv1;
                        best_postdiv2 = postdiv2;
                    }
                }
            }
        }
    }

    if (best_fb_divider == 0) {
        return false;
    }

    ESP_LOGI(TAG, "Frequency: %g MHz (fb_divider: %d, refdiv: %d, postdiv1: %d, postdiv2: %d, VCO %g MHz)", best_freq, best_fb_divider, best_refdiv, best_postdiv1, best_postdiv2, min_vco_freq);

    *actual_freq = best_freq;
    *fb_divider = best_fb_divider;
    *refdiv = best_refdiv;
    *postdiv1 = best_postdiv1;
    *postdiv2 = best_postdiv2;
    return true;
}

void pll_get_parameters(float target_freq, uint16_t fb_divider_min, uint16_t fb_divider_max,
                        uint8_t *fb_divider, uint8_t *refdiv, uint8_t *postdiv1, uint8_t *postdiv2,
                        float *actual_freq)
{
    if (!pll_search(target_freq, fb_divider_min, fb_divider_max, 0, 0, 0,
                    fb_divider, refdiv, postdiv1, postdiv2, actual_freq)) {
        ESP_LOGE(TAG, "No PLL setting for %g MHz", target_freq);
        *actual_freq = 0; *fb_divider = 0; *refdiv = 0; *postdiv1 = 0; *postdiv2 = 0;
    }
}

// tune22 (bm13xx-rs bm13xx-asic/src/pll.rs, Pll::set_frequency): keep the VCO at or under 3200 MHz, and at or
// under 3125 MHz with refdiv 1. The unrestricted search above picks refdiv 1 for some targets, which puts the
// VCO at 3.6-6 GHz with the BM1368/BM1370 feedback ranges. Falls back to the unrestricted search if nothing fits.
void pll_get_parameters_vco_limited(float target_freq, uint16_t fb_divider_min, uint16_t fb_divider_max,
                                    uint8_t *fb_divider, uint8_t *refdiv, uint8_t *postdiv1, uint8_t *postdiv2,
                                    float *actual_freq)
{
    if (pll_search(target_freq, fb_divider_min, fb_divider_max,
                   PLL_VCO_MIN_MHZ, PLL_VCO_MAX_MHZ, PLL_VCO_MAX_REFDIV1_MHZ,
                   fb_divider, refdiv, postdiv1, postdiv2, actual_freq)) {
        return;
    }
    ESP_LOGW(TAG, "No PLL setting for %g MHz with the VCO in range; using the unrestricted search", target_freq);
    pll_get_parameters(target_freq, fb_divider_min, fb_divider_max, fb_divider, refdiv, postdiv1, postdiv2, actual_freq);
}
