#ifndef PLL_H_
#define PLL_H_

#include <stdint.h>
#include <stdbool.h>

#define FREQ_MULT 25.0 // MHz

void pll_get_parameters(float target_freq, uint16_t fb_divider_min, uint16_t fb_divider_max, 
                        uint8_t *fb_divider, uint8_t *refdiv, uint8_t *postdiv1, uint8_t *postdiv2,
                        float *actual_freq);

// tune22: VCO limits used by bm13xx-rs (bm13xx-asic/src/pll.rs) for the BM1366/BM1368/BM1370 PLLs
#define PLL_VCO_MIN_MHZ 0.0f             // bm13xx-rs also wants > 2000 MHz; not enforced here: the BM1368 range (fb 144+) picks
                                         // 1800-1999 MHz at common clocks (450, 475 MHz) today, and changing those is a separate test
#define PLL_VCO_MAX_MHZ 3200.0f
#define PLL_VCO_MAX_REFDIV1_MHZ 3125.0f

// Same search as pll_get_parameters, but only divider sets whose VCO is inside the limits above.
void pll_get_parameters_vco_limited(float target_freq, uint16_t fb_divider_min, uint16_t fb_divider_max,
                                    uint8_t *fb_divider, uint8_t *refdiv, uint8_t *postdiv1, uint8_t *postdiv2,
                                    float *actual_freq);

#endif /* PLL_H_ */
