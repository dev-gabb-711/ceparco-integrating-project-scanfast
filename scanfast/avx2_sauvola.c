#include "scanfast.h"
#include <immintrin.h>
#include <intrin.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

int scanfast_cpu_supports_avx2(void) {
    int info[4] = { 0 };
    __cpuid(info, 0);
    int max_id = info[0];
    if (max_id < 7) return 0;

    // Check OSXSAVE (ECX bit 27) and AVX (ECX bit 28) in leaf 1
    __cpuid(info, 1);
    int osxsave = (info[2] & (1 << 27)) != 0;
    int avx = (info[2] & (1 << 28)) != 0;
    if (!osxsave || !avx) return 0;

    // Verify OS saves/restores YMM state (XCR0 bits 1 and 2)
    unsigned long long xcr0 = _xgetbv(0);
    if ((xcr0 & 0x6ULL) != 0x6ULL) return 0;

    // Check AVX2 (EBX bit 5) in leaf 7, subleaf 0
    __cpuidex(info, 7, 0);
    return (info[1] & (1 << 5)) != 0;
}

// 8-lane uint32_t horizontal prefix sum across both 128-bit lanes of a YMM register
static inline __m256i prefix_sum_epi32(__m256i v) {
    v = _mm256_add_epi32(v, _mm256_slli_si256(v, 4));
    v = _mm256_add_epi32(v, _mm256_slli_si256(v, 8));

    __m256i lane3 = _mm256_permutevar8x32_epi32(v, _mm256_set1_epi32(3));
    __m256i upper_add = _mm256_blend_epi32(_mm256_setzero_si256(), lane3, 0xF0);
    return _mm256_add_epi32(v, upper_add);
}

// 4-lane uint64_t horizontal prefix sum across both 128-bit lanes of a YMM register
static inline __m256i prefix_sum_epi64(__m256i v) {
    v = _mm256_add_epi64(v, _mm256_slli_si256(v, 8));

    __m256i qword1 = _mm256_permute4x64_epi64(v, 0x55);
    __m256i upper_add = _mm256_blend_epi32(_mm256_setzero_si256(), qword1, 0xF0);
    return _mm256_add_epi64(v, upper_add);
}

void integral_images_avx2(const uint8_t* gray, uint32_t* sum_ii, uint64_t* sq_ii, int w, int h) {
    size_t stride = (size_t)w + 1;

    memset(sum_ii, 0, stride * sizeof(uint32_t));
    memset(sq_ii, 0, stride * sizeof(uint64_t));

    const __m256i idx_last32 = _mm256_set1_epi32(7);

    for (int y = 0; y < h; y++) {
        const uint8_t* src_row = gray + (size_t)y * w;
        const uint32_t* prev_sum = sum_ii + (size_t)y * stride;
        const uint64_t* prev_sq = sq_ii + (size_t)y * stride;
        uint32_t* curr_sum = sum_ii + (size_t)(y + 1) * stride;
        uint64_t* curr_sq = sq_ii + (size_t)(y + 1) * stride;

        curr_sum[0] = 0;
        curr_sq[0] = 0;

        __m256i carry32 = _mm256_setzero_si256();
        __m256i carry64 = _mm256_setzero_si256();

        int x = 0;
        for (; x + 8 <= w; x += 8) {
            __m128i p8 = _mm_loadl_epi64((const __m128i*)(src_row + x));
            __m256i p32 = _mm256_cvtepu8_epi32(p8);

            // 1. Intensity sum integral image (uint32_t)
            __m256i local_sum32 = prefix_sum_epi32(p32);
            __m256i row_sum32 = _mm256_add_epi32(local_sum32, carry32);
            carry32 = _mm256_permutevar8x32_epi32(row_sum32, idx_last32);

            __m256i above_sum32 = _mm256_loadu_si256((const __m256i*)(prev_sum + x + 1));
            _mm256_storeu_si256((__m256i*)(curr_sum + x + 1), _mm256_add_epi32(row_sum32, above_sum32));

            // 2. Squared intensity integral image (uint64_t)
            __m256i sq32 = _mm256_mullo_epi32(p32, p32);
            __m256i sq64_lo = _mm256_cvtepu32_epi64(_mm256_castsi256_si128(sq32));
            __m256i sq64_hi = _mm256_cvtepu32_epi64(_mm256_extracti128_si256(sq32, 1));

            __m256i row_sq64_lo = _mm256_add_epi64(prefix_sum_epi64(sq64_lo), carry64);
            carry64 = _mm256_permute4x64_epi64(row_sq64_lo, 0xFF);

            __m256i row_sq64_hi = _mm256_add_epi64(prefix_sum_epi64(sq64_hi), carry64);
            carry64 = _mm256_permute4x64_epi64(row_sq64_hi, 0xFF);

            __m256i above_sq64_lo = _mm256_loadu_si256((const __m256i*)(prev_sq + x + 1));
            __m256i above_sq64_hi = _mm256_loadu_si256((const __m256i*)(prev_sq + x + 5));

            _mm256_storeu_si256((__m256i*)(curr_sq + x + 1), _mm256_add_epi64(row_sq64_lo, above_sq64_lo));
            _mm256_storeu_si256((__m256i*)(curr_sq + x + 5), _mm256_add_epi64(row_sq64_hi, above_sq64_hi));
        }

        uint32_t row_sum = (uint32_t)_mm256_extract_epi32(carry32, 0);
        uint64_t row_sq = (uint64_t)_mm256_extract_epi64(carry64, 0);

        for (; x < w; x++) {
            uint32_t p = src_row[x];
            row_sum += p;
            row_sq += (uint64_t)p * (uint64_t)p;

            curr_sum[x + 1] = prev_sum[x + 1] + row_sum;
            curr_sq[x + 1] = prev_sq[x + 1] + row_sq;
        }
    }
}

// Lossless uint32_t -> float32 conversion matching C's (float)(uint32_t) cast bit-for-bit
static inline __m256 cvt_epu32_ps(__m256i v) {
    const __m256i mask_lo16 = _mm256_set1_epi32(0x0000FFFF);
    const __m256 scale_hi16 = _mm256_set1_ps(65536.0f);

    __m256i hi16 = _mm256_srli_epi32(v, 16);
    __m256i lo16 = _mm256_and_si256(v, mask_lo16);

    __m256 fhi = _mm256_cvtepi32_ps(hi16);
    __m256 flo = _mm256_cvtepi32_ps(lo16);
    return _mm256_fmadd_ps(fhi, scale_hi16, flo);
}

// Lossless uint64_t (8 qwords) -> float32 (8 floats) conversion
static inline __m256 cvt_epu64x8_ps(__m256i lo4, __m256i hi4) {
    const __m256 scale_hi32 = _mm256_set1_ps(4294967296.0f); // 2^32

    __m256 lo_shuf = _mm256_shuffle_ps(_mm256_castsi256_ps(lo4), _mm256_castsi256_ps(hi4), _MM_SHUFFLE(2, 0, 2, 0));
    __m256 hi_shuf = _mm256_shuffle_ps(_mm256_castsi256_ps(lo4), _mm256_castsi256_ps(hi4), _MM_SHUFFLE(3, 1, 3, 1));

    __m256i lo32 = _mm256_permute4x64_epi64(_mm256_castps_si256(lo_shuf), 0xD8);
    __m256i hi32 = _mm256_permute4x64_epi64(_mm256_castps_si256(hi_shuf), 0xD8);

    __m256 flo = cvt_epu32_ps(lo32);
    __m256 fhi = cvt_epu32_ps(hi32);
    return _mm256_fmadd_ps(fhi, scale_hi32, flo);
}

// Evaluate Sauvola comparison for 8 interior pixels, returning 8 x 32-bit masks (0xFFFFFFFF or 0)
static inline __m256i eval_sauvola_vec8(
    const uint8_t* src_ptr,
    const uint32_t* top_sum, const uint32_t* bot_sum,
    const uint64_t* top_sq, const uint64_t* bot_sq,
    int x1, int x2_plus_1,
    __m256 v_inv_area, __m256 v_one, __m256 v_k, __m256 v_inv_r,
    __m256 v_var_floor, __m256 v_fallback
) {
    __m256i s_br = _mm256_loadu_si256((const __m256i*)(bot_sum + x2_plus_1));
    __m256i s_tr = _mm256_loadu_si256((const __m256i*)(top_sum + x2_plus_1));
    __m256i s_bl = _mm256_loadu_si256((const __m256i*)(bot_sum + x1));
    __m256i s_tl = _mm256_loadu_si256((const __m256i*)(top_sum + x1));
    __m256i sum_u32 = _mm256_add_epi32(_mm256_sub_epi32(s_br, s_tr), _mm256_sub_epi32(s_tl, s_bl));

    __m256i q_br0 = _mm256_loadu_si256((const __m256i*)(bot_sq + x2_plus_1));
    __m256i q_tr0 = _mm256_loadu_si256((const __m256i*)(top_sq + x2_plus_1));
    __m256i q_bl0 = _mm256_loadu_si256((const __m256i*)(bot_sq + x1));
    __m256i q_tl0 = _mm256_loadu_si256((const __m256i*)(top_sq + x1));
    __m256i sq_lo4 = _mm256_add_epi64(_mm256_sub_epi64(q_br0, q_tr0), _mm256_sub_epi64(q_tl0, q_bl0));

    __m256i q_br1 = _mm256_loadu_si256((const __m256i*)(bot_sq + x2_plus_1 + 4));
    __m256i q_tr1 = _mm256_loadu_si256((const __m256i*)(top_sq + x2_plus_1 + 4));
    __m256i q_bl1 = _mm256_loadu_si256((const __m256i*)(bot_sq + x1 + 4));
    __m256i q_tl1 = _mm256_loadu_si256((const __m256i*)(top_sq + x1 + 4));
    __m256i sq_hi4 = _mm256_add_epi64(_mm256_sub_epi64(q_br1, q_tr1), _mm256_sub_epi64(q_tl1, q_bl1));

    __m256 sum_f = cvt_epu32_ps(sum_u32);
    __m256 sq_f = cvt_epu64x8_ps(sq_lo4, sq_hi4);

    __m256 mean = _mm256_mul_ps(sum_f, v_inv_area);
    __m256 mean_sq = _mm256_mul_ps(sq_f, v_inv_area);
    __m256 variance = _mm256_sub_ps(mean_sq, _mm256_mul_ps(mean, mean));

    __m256 stddev = _mm256_sqrt_ps(_mm256_max_ps(variance, _mm256_setzero_ps()));
    __m256 ratio = _mm256_sub_ps(_mm256_mul_ps(stddev, v_inv_r), v_one);
    __m256 factor = _mm256_add_ps(v_one, _mm256_mul_ps(v_k, ratio));
    __m256 sauvola_t = _mm256_mul_ps(mean, factor);

    __m256 low_var_mask = _mm256_cmp_ps(variance, v_var_floor, _CMP_LE_OQ);
    __m256 thresh = _mm256_blendv_ps(sauvola_t, v_fallback, low_var_mask);

    __m128i p8 = _mm_loadl_epi64((const __m128i*)src_ptr);
    __m256 pix_f = _mm256_cvtepi32_ps(_mm256_cvtepu8_epi32(p8));
    return _mm256_castps_si256(_mm256_cmp_ps(pix_f, thresh, _CMP_GT_OQ));
}

static inline uint8_t eval_sauvola_scalar(
    uint8_t pix,
    const uint32_t* top_sum, const uint32_t* bot_sum,
    const uint64_t* top_sq, const uint64_t* bot_sq,
    int x1, int x2, int box_h, float k, float inv_r
) {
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
    return ((float)pix > thresh) ? 255 : 0;
}

void sauvola_binarize_avx2(const uint8_t* gray, uint8_t* bin_out, int w, int h, ScanFastConfig cfg) {
    if (!gray || !bin_out || w <= 0 || h <= 0) return;

    if (!scanfast_cpu_supports_avx2()) {
        sauvola_binarize_c(gray, bin_out, w, h, cfg);
        return;
    }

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

    integral_images_avx2(gray, sum_ii, sq_ii, w, h);

    int win = scanfast_resolve_window(w, h, cfg.window_size);
    int half = win / 2;
    float k = cfg.sauvola_k;
    float r = (cfg.sauvola_r > 0.0f) ? cfg.sauvola_r : 128.0f;
    float inv_r = 1.0f / r;

    const __m256 v_one = _mm256_set1_ps(1.0f);
    const __m256 v_k = _mm256_set1_ps(k);
    const __m256 v_inv_r = _mm256_set1_ps(inv_r);
    const __m256 v_var_floor = _mm256_set1_ps(SAUVOLA_VAR_FLOOR);
    const __m256 v_fallback = _mm256_set1_ps(SAUVOLA_FALLBACK_THRESH);

    int left_end = (half < w) ? half : w;
    int right_start = (w - half > left_end) ? (w - half) : left_end;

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

        // 1. Left border (scalar)
        for (int x = 0; x < left_end; x++) {
            int x2 = (x + half >= w) ? (w - 1) : (x + half);
            dst_row[x] = eval_sauvola_scalar(src_row[x], top_sum, bot_sum, top_sq, bot_sq, 0, x2, box_h, k, inv_r);
        }

        // 2. Interior columns: 16-pixel unrolled AVX2 vector loop
        __m256 v_inv_area = _mm256_set1_ps(1.0f / (float)(win * box_h));
        int x = left_end;

        for (; x + 16 <= right_start; x += 16) {
            int x1 = x - half;
            int x2_plus_1 = x + half + 1;

            __m256i cmp0 = eval_sauvola_vec8(src_row + x, top_sum, bot_sum, top_sq, bot_sq,
                x1, x2_plus_1, v_inv_area, v_one, v_k, v_inv_r, v_var_floor, v_fallback);
            __m256i cmp1 = eval_sauvola_vec8(src_row + x + 8, top_sum, bot_sum, top_sq, bot_sq,
                x1 + 8, x2_plus_1 + 8, v_inv_area, v_one, v_k, v_inv_r, v_var_floor, v_fallback);

            __m256i packed16 = _mm256_packs_epi32(cmp0, cmp1);
            packed16 = _mm256_permute4x64_epi64(packed16, 0xD8);
            __m128i packed8 = _mm_packs_epi16(_mm256_castsi256_si128(packed16),
                _mm256_extracti128_si256(packed16, 1));
            _mm_storeu_si128((__m128i*)(dst_row + x), packed8);
        }

        // 3. Remaining interior tail + right border (scalar)
        for (; x < w; x++) {
            int x1 = (x - half < 0) ? 0 : (x - half);
            int x2 = (x + half >= w) ? (w - 1) : (x + half);
            dst_row[x] = eval_sauvola_scalar(src_row[x], top_sum, bot_sum, top_sq, bot_sq, x1, x2, box_h, k, inv_r);
        }
    }

    free(sum_ii);
    free(sq_ii);
}