#include "scanfast.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void rgb_to_gray(const uint8_t* src, uint8_t* gray, int w, int h, int channels) {
    size_t n = (size_t)w * (size_t)h;

    if (channels == 1) {
        memcpy(gray, src, n);
        return;
    }

    if (channels == 2) {
        // Grayscale + Alpha: composite onto white background[cite: 4]
        for (size_t i = 0; i < n; i++) {
            uint32_t g = src[i * 2 + 0];
            uint32_t a = src[i * 2 + 1];
            gray[i] = (uint8_t)((g * a + 255U * (255U - a) + 127U) / 255U);
        }
        return;
    }

    if (channels == 3) {
        for (size_t i = 0; i < n; i++) {
            uint32_t r = src[i * 3 + 0];
            uint32_t g = src[i * 3 + 1];
            uint32_t b = src[i * 3 + 2];
            gray[i] = (uint8_t)((77U * r + 150U * g + 29U * b) >> 8);
        }
        return;
    }

    if (channels == 4) {
        // RGBA: compute luminance and composite onto white background[cite: 4]
        for (size_t i = 0; i < n; i++) {
            uint32_t r = src[i * 4 + 0];
            uint32_t g = src[i * 4 + 1];
            uint32_t b = src[i * 4 + 2];
            uint32_t a = src[i * 4 + 3];
            uint32_t y = (77U * r + 150U * g + 29U * b) >> 8;
            gray[i] = (uint8_t)((y * a + 255U * (255U - a) + 127U) / 255U);
        }
    }
}

static uint8_t median9(uint8_t v[9]) {
    for (int i = 1; i < 9; i++) {
        uint8_t key = v[i];
        int j = i - 1;
        while (j >= 0 && v[j] > key) {
            v[j + 1] = v[j];
            j--;
        }
        v[j + 1] = key;
    }
    return v[4];
}

void selective_median(const uint8_t* gray, uint8_t* out, int w, int h, int thresh) {
    if (w < 3 || h < 3) {
        memcpy(out, gray, (size_t)w * (size_t)h);
        return;
    }

    // Keep 1-pixel top and bottom borders unchanged[cite: 4]
    memcpy(out, gray, (size_t)w);
    memcpy(out + (size_t)(h - 1) * w, gray + (size_t)(h - 1) * w, (size_t)w);

    int scaled_thresh = 9 * thresh;

    for (int y = 1; y < h - 1; y++) {
        const uint8_t* prev = gray + (size_t)(y - 1) * w;
        const uint8_t* curr = gray + (size_t)y * w;
        const uint8_t* next = gray + (size_t)(y + 1) * w;
        uint8_t* dst = out + (size_t)y * w;

        dst[0] = curr[0];
        dst[w - 1] = curr[w - 1];

        for (int x = 1; x < w - 1; x++) {
            uint8_t win[9] = {
                prev[x - 1], prev[x], prev[x + 1],
                curr[x - 1], curr[x], curr[x + 1],
                next[x - 1], next[x], next[x + 1]
            };

            int sum = win[0] + win[1] + win[2] +
                win[3] + win[4] + win[5] +
                win[6] + win[7] + win[8];

            // Avoid division: |center - (sum / 9)| > thresh  <=>  |9 * center - sum| > 9 * thresh[cite: 4]
            int diff = 9 * (int)win[4] - sum;
            if (diff < 0) diff = -diff;

            dst[x] = (diff > scaled_thresh) ? median9(win) : win[4];
        }
    }
}

int scanfast_resolve_window(int w, int h, int requested) {
    int min_dim = (w < h) ? w : h;
    if (min_dim <= 1) return 1;

    int win = requested;
    if (win <= 0) {
        // Scale window to ~1/16th of the shorter image dimension, clamped to [15, 127]
        win = min_dim / 16;
        if (win < 15) win = 15;
        if (win > 127) win = 127;
    }

    if (win > min_dim) win = min_dim;
    if ((win & 1) == 0) win--;
    if (win < 1) win = 1;
    return win;
}

void integral_images_c(const uint8_t* gray, uint32_t* sum_ii, uint64_t* sq_ii, int w, int h) {
    size_t stride = (size_t)w + 1;

    // Zero top border row (y = 0)
    memset(sum_ii, 0, stride * sizeof(uint32_t));
    memset(sq_ii, 0, stride * sizeof(uint64_t));

    for (int y = 0; y < h; y++) {
        const uint8_t* src_row = gray + (size_t)y * w;
        const uint32_t* prev_sum = sum_ii + (size_t)y * stride;
        const uint64_t* prev_sq = sq_ii + (size_t)y * stride;
        uint32_t* curr_sum = sum_ii + (size_t)(y + 1) * stride;
        uint64_t* curr_sq = sq_ii + (size_t)(y + 1) * stride;

        curr_sum[0] = 0;
        curr_sq[0] = 0;

        uint32_t row_sum = 0;
        uint64_t row_sq = 0;

        for (int x = 0; x < w; x++) {
            uint32_t p = src_row[x];
            row_sum += p;
            row_sq += (uint64_t)p * (uint64_t)p;

            curr_sum[x + 1] = prev_sum[x + 1] + row_sum;
            curr_sq[x + 1] = prev_sq[x + 1] + row_sq;
        }
    }
}

void sauvola_binarize_c(const uint8_t* gray, uint8_t* bin_out, int w, int h, ScanFastConfig cfg) {
    if (!gray || !bin_out || w <= 0 || h <= 0) return;

    size_t stride = (size_t)w + 1;
    size_t ii_elems = stride * ((size_t)h + 1);

    uint32_t* sum_ii = (uint32_t*)malloc(ii_elems * sizeof(uint32_t));
    uint64_t* sq_ii = (uint64_t*)malloc(ii_elems * sizeof(uint64_t));
    if (!sum_ii || !sq_ii) {
        free(sum_ii);
        free(sq_ii);
        memcpy(bin_out, gray, (size_t)w * (size_t)h);
        return;
    }

    integral_images_c(gray, sum_ii, sq_ii, w, h);

    int win = scanfast_resolve_window(w, h, cfg.window_size);
    int half = win / 2;
    float k = cfg.sauvola_k;
    float r = (cfg.sauvola_r > 0.0f) ? cfg.sauvola_r : 128.0f;
    float inv_r = 1.0f / r;

    for (int y = 0; y < h; y++) {
        int y1 = (y - half < 0) ? 0 : (y - half);
        int y2 = (y + half >= h) ? (h - 1) : (y + half);
        int box_h = y2 - y1 + 1;

        const uint32_t* top_sum = sum_ii + (size_t)y1 * stride;
        const uint32_t* bot_sum = sum_ii + (size_t)(y2 + 1) * stride;
        const uint64_t* top_sq = sq_ii + (size_t)y1 * stride;
        const uint64_t* bot_sq = sq_ii + (size_t)(y2 + 1) * stride;

        const uint8_t* src_row = gray + (size_t)y * w;
        uint8_t* dst_row = bin_out + (size_t)y * w;

        for (int x = 0; x < w; x++) {
            int x1 = (x - half < 0) ? 0 : (x - half);
            int x2 = (x + half >= w) ? (w - 1) : (x + half);
            float inv_area = 1.0f / (float)((x2 - x1 + 1) * box_h);

            uint32_t s = bot_sum[x2 + 1] - top_sum[x2 + 1] - bot_sum[x1] + top_sum[x1];
            uint64_t sq = bot_sq[x2 + 1] - top_sq[x2 + 1] - bot_sq[x1] + top_sq[x1];

            float mean = (float)s * inv_area;
            float variance = (float)sq * inv_area - mean * mean;

            float thresh;
            if (variance <= SAUVOLA_VAR_FLOOR) {
                thresh = SAUVOLA_FALLBACK_THRESH;
            }
            else {
                float stddev = sqrtf(variance);
                thresh = mean * (1.0f + k * (stddev * inv_r - 1.0f));
            }

            dst_row[x] = ((float)src_row[x] > thresh) ? 255 : 0;
        }
    }

    free(sum_ii);
    free(sq_ii);
}