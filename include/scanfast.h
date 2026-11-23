#ifndef SCANFAST_H
#define SCANFAST_H

#include <stdint.h>

#define MAX_IMAGE_PIXELS 16777216  // 4096 x 4096 pixel cap

// Low-variance fallback parameters to prevent threshold inversion in flat regions
#define SAUVOLA_VAR_FLOOR       1.0f
#define SAUVOLA_FALLBACK_THRESH 50.0f

typedef struct {
    int noise_thresh;   // Zhu & Huang threshold (default: 30)
    float sauvola_k;    // Sauvola sensitivity k (default: 0.2)
    float sauvola_r;    // Dynamic range R (default: 128.0)
    int window_size;    // 0 = auto-select from image dimensions
} ScanFastConfig;

// Runtime CPU capability check (CPUID + OS XSAVE for YMM registers)
int scanfast_cpu_supports_avx2(void);

void rgb_to_gray(const uint8_t* src, uint8_t* gray, int w, int h, int channels);

void selective_median(const uint8_t* gray, uint8_t* out, int w, int h, int thresh);

int scanfast_resolve_window(int w, int h, int requested);

void integral_images_c(const uint8_t* gray, uint32_t* sum_ii, uint64_t* sq_ii, int w, int h);
void integral_images_avx2(const uint8_t* gray, uint32_t* sum_ii, uint64_t* sq_ii, int w, int h);

void sauvola_binarize_c(const uint8_t* gray, uint8_t* bin_out, int w, int h, ScanFastConfig cfg);
void sauvola_binarize_avx2(const uint8_t* gray, uint8_t* bin_out, int w, int h, ScanFastConfig cfg);

#endif