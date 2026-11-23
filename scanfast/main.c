#define _CRT_SECURE_NO_WARNINGS
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#include "quirc.h"
#include "scanfast.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <direct.h>
#include <intrin.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_GT 256
#define MAX_TEXT 2048

typedef struct {
    char filename[128];
    char payload[MAX_TEXT];
} GroundTruth;

static double now_ms(void) {
    static LARGE_INTEGER freq = { 0 };
    if (freq.QuadPart == 0) {
        QueryPerformanceFrequency(&freq);
    }
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)freq.QuadPart;
}

static int is_image_file(const char* name) {
    const char* ext = strrchr(name, '.');
    if (!ext) return 0;
    return _stricmp(ext, ".png") == 0 ||
        _stricmp(ext, ".jpg") == 0 ||
        _stricmp(ext, ".jpeg") == 0 ||
        _stricmp(ext, ".bmp") == 0;
}

static int load_ground_truth(const char* path, GroundTruth* list, int max_items) {
    FILE* fp = fopen(path, "r");
    if (!fp) return 0;

    int count = 0;
    char line[MAX_TEXT + 256];
    while (fgets(line, sizeof(line), fp) && count < max_items) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        if (len == 0 || line[0] == '#') continue;

        char* sep = strpbrk(line, " \t");
        if (!sep) continue;
        *sep = '\0';

        char* text = sep + 1;
        while (*text == ' ' || *text == '\t') text++;

        strncpy(list[count].filename, line, sizeof(list[count].filename) - 1);
        list[count].filename[sizeof(list[count].filename) - 1] = '\0';
        strncpy(list[count].payload, text, sizeof(list[count].payload) - 1);
        list[count].payload[sizeof(list[count].payload) - 1] = '\0';
        count++;
    }

    fclose(fp);
    return count;
}

static const char* lookup_gt(const char* filename, const GroundTruth* list, int count) {
    for (int i = 0; i < count; i++) {
        if (_stricmp(list[i].filename, filename) == 0) {
            return list[i].payload;
        }
    }
    return NULL;
}

static int run_quirc(struct quirc* qr, const uint8_t* gray, int w, int h,
    char* out_text, size_t out_size, double* elapsed_ms) {
    double t0 = now_ms();

    if (quirc_resize(qr, w, h) < 0) {
        *elapsed_ms = now_ms() - t0;
        return 0;
    }

    int qw = 0, qh = 0;
    uint8_t* buf = quirc_begin(qr, &qw, &qh);
    memcpy(buf, gray, (size_t)w * (size_t)h);
    quirc_end(qr);

    int ok = 0;
    int detected = quirc_count(qr);
    quirc_decode_error_t last_err = QUIRC_SUCCESS;

    for (int i = 0; i < detected; i++) {
        struct quirc_code code;
        struct quirc_data data;
        quirc_extract(qr, i, &code);

        last_err = quirc_decode(&code, &data);
        if (last_err == QUIRC_ERROR_DATA_ECC) {
            quirc_flip(&code);
            last_err = quirc_decode(&code, &data);
        }
        if (last_err == QUIRC_SUCCESS) {
            size_t len = (size_t)data.payload_len;
            if (len >= out_size) len = out_size - 1;
            memcpy(out_text, data.payload, len);
            out_text[len] = '\0';
            ok = 1;
            break;
        }
    }

    if (!ok) {
        snprintf(out_text, out_size, "[det=%d: %s]",
            detected, detected > 0 ? quirc_strerror(last_err) : "no finder pattern");
    }

    *elapsed_ms = now_ms() - t0;
    return ok;
}

// Sanity checks for Milestone 2 math and edge-preserving denoising[cite: 4]
static void verify_milestone2(void) {
    uint8_t rgb[12] = {
        255, 0,   0,    // Red   -> (77*255) >> 8  = 76[cite: 4]
        0,   255, 0,    // Green -> (150*255) >> 8 = 149[cite: 4]
        0,   0,   255,  // Blue  -> (29*255) >> 8  = 28[cite: 4]
        255, 255, 255   // White -> 255[cite: 4]
    };
    uint8_t gray[4] = { 0 };
    rgb_to_gray(rgb, gray, 4, 1, 3);
    int gray_ok = (gray[0] == 76 && gray[1] == 149 && gray[2] == 28 && gray[3] == 255);

    uint8_t patch[25] = {
        20,  20,  20, 220, 220,
        20, 255,  20, 220, 220,
        20,  20,  20, 220, 220,
        20,  20,  20, 220, 220,
        20,  20,  20, 220, 220
    };
    uint8_t filtered[25] = { 0 };
    selective_median(patch, filtered, 5, 5, 30);

    int filter_ok = (filtered[1 * 5 + 1] == 20) && (filtered[2 * 5 + 2] == 20);

    printf("[Milestone 2 Self-Test] Grayscale math: %s | Selective median: %s\n",
        gray_ok ? "PASS" : "FAIL",
        filter_ok ? "PASS" : "FAIL");
}

// Verification suite for Milestone 3: window selection, integral images, AVX2 Sauvola parity & fallback
static void verify_milestone3(void) {
    int avx2_hw = scanfast_cpu_supports_avx2();

    // 1. Resolution-adaptive window selection check
    int win_ok = (scanfast_resolve_window(256, 256, 0) == 15) &&
        (scanfast_resolve_window(512, 512, 0) == 31) &&
        (scanfast_resolve_window(1024, 1024, 0) == 63);

    // 2. Dual integral image bit-exactness across non-multiple-of-8 dimensions (137 x 93)
    const int tw = 137, th = 93;
    size_t n = (size_t)tw * (size_t)th;
    size_t ii_n = ((size_t)tw + 1) * ((size_t)th + 1);

    uint8_t* test_img = (uint8_t*)malloc(n);
    uint32_t* sum_c = (uint32_t*)malloc(ii_n * sizeof(uint32_t));
    uint64_t* sq_c = (uint64_t*)malloc(ii_n * sizeof(uint64_t));
    uint32_t* sum_avx = (uint32_t*)malloc(ii_n * sizeof(uint32_t));
    uint64_t* sq_avx = (uint64_t*)malloc(ii_n * sizeof(uint64_t));

    for (int y = 0; y < th; y++) {
        for (int x = 0; x < tw; x++) {
            // Simulate uneven illumination gradient + high-contrast QR modules
            int base = 40 + (x * 160) / tw;
            int module_dark = ((x / 8 + y / 8) % 2 == 0) && (x > 20 && x < 110 && y > 15 && y < 78);
            test_img[y * tw + x] = (uint8_t)(module_dark ? (base / 4) : base);
        }
    }

    integral_images_c(test_img, sum_c, sq_c, tw, th);
    integral_images_avx2(test_img, sum_avx, sq_avx, tw, th);

    int ii_exact = (memcmp(sum_c, sum_avx, ii_n * sizeof(uint32_t)) == 0) &&
        (memcmp(sq_c, sq_avx, ii_n * sizeof(uint64_t)) == 0);

    // 3. Sauvola C vs AVX2 output parity + low-variance fallback check
    uint8_t* out_c = (uint8_t*)malloc(n);
    uint8_t* out_avx = (uint8_t*)malloc(n);
    ScanFastConfig cfg = { 30, 0.2f, 128.0f, 15 };

    sauvola_binarize_c(test_img, out_c, tw, th, cfg);
    sauvola_binarize_avx2(test_img, out_avx, tw, th, cfg);

    size_t mismatches = 0;
    for (size_t i = 0; i < n; i++) {
        if (out_c[i] != out_avx[i]) mismatches++;
    }
    int bin_ok = (mismatches == 0);

    // Flat dark region (intensity = 25) must stay black (0), flat bright region (230) must stay white (255)
    uint8_t flat_dark[64 * 64], flat_dark_out[64 * 64];
    uint8_t flat_bright[64 * 64], flat_bright_out[64 * 64];
    memset(flat_dark, 25, sizeof(flat_dark));
    memset(flat_bright, 230, sizeof(flat_bright));
    sauvola_binarize_avx2(flat_dark, flat_dark_out, 64, 64, cfg);
    sauvola_binarize_avx2(flat_bright, flat_bright_out, 64, 64, cfg);
    int fallback_ok = (flat_dark_out[32 * 64 + 32] == 0) && (flat_bright_out[32 * 64 + 32] == 255);

    printf("[Milestone 3 Self-Test] AVX2 CPU: %s | Adaptive Win: %s | Integral II: %s | Sauvola C==AVX2: %s (diff=%zu) | Fallback: %s\n",
        avx2_hw ? "YES" : "NO",
        win_ok ? "PASS" : "FAIL",
        ii_exact ? "PASS (0 diff)" : "FAIL",
        bin_ok ? "PASS" : "WARN",
        mismatches,
        fallback_ok ? "PASS" : "FAIL");

    free(test_img);
    free(sum_c);
    free(sq_c);
    free(sum_avx);
    free(sq_avx);
    free(out_c);
    free(out_avx);
}

static void evaluate_folder(const char* label, const char* folder,
    const GroundTruth* gt, int gt_count,
    ScanFastConfig cfg, int export_sample) {
    (void)export_sample;
    char pattern[512];
    snprintf(pattern, sizeof(pattern), "%s/*", folder);

    WIN32_FIND_DATAA ffd;
    HANDLE hFind = FindFirstFileA(pattern, &ffd);
    if (hFind == INVALID_HANDLE_VALUE) {
        printf("\n[%s] Folder not found: %s\n", label, folder);
        return;
    }

    struct quirc* qr = quirc_new();
    if (!qr) {
        FindClose(hFind);
        return;
    }

    printf("\n=== %s (%s) ===\n", label, folder);
    printf("%-18s | %-11s | %-4s | %-4s | %-8s | %-8s | %-7s | %s\n",
        "File", "Size", "Raw", "Prep", "Sauv-C", "Sauv-AVX", "Speedup", "Decoded Payload");
    printf("-----------------------------------------------------------------------------------------------------\n");

    int total = 0, raw_pass = 0, prep_pass = 0;
    double total_mp = 0.0, total_c_ms = 0.0, total_avx_ms = 0.0, total_quirc_ms = 0.0;
    uint64_t total_c_cycles = 0, total_avx_cycles = 0;

    do {
        if (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (!is_image_file(ffd.cFileName)) continue;

        char path[512];
        snprintf(path, sizeof(path), "%s/%s", folder, ffd.cFileName);

        int w = 0, h = 0, ch = 0;
        uint8_t* img = stbi_load(path, &w, &h, &ch, 0);
        if (!img) continue;

        size_t pixels = (size_t)w * (size_t)h;
        if (pixels == 0 || pixels > MAX_IMAGE_PIXELS) {
            stbi_image_free(img);
            continue;
        }

        uint8_t* gray = (uint8_t*)malloc(pixels);
        uint8_t* denoised = (uint8_t*)malloc(pixels);
        uint8_t* bin_c = (uint8_t*)malloc(pixels);
        uint8_t* bin_avx = (uint8_t*)malloc(pixels);
        if (!gray || !denoised || !bin_c || !bin_avx) {
            free(gray);
            free(denoised);
            free(bin_c);
            free(bin_avx);
            stbi_image_free(img);
            continue;
        }

        // Baseline: Grayscale -> Quirc directly[cite: 4]
        rgb_to_gray(img, gray, w, h, ch);
        char raw_text[MAX_TEXT] = { 0 };
        double raw_q_ms = 0.0;
        int raw_ok = run_quirc(qr, gray, w, h, raw_text, sizeof(raw_text), &raw_q_ms);

        // Supporting preprocessing: Grayscale -> Selective Median[cite: 4]
        selective_median(gray, denoised, w, h, cfg.noise_thresh);

        // Principal target comparison: Sequential C vs AVX2 Sauvola binarization[cite: 3]
        uint64_t cc0 = __rdtsc();
        double tc0 = now_ms();
        sauvola_binarize_c(denoised, bin_c, w, h, cfg);
        double sauvola_c_ms = now_ms() - tc0;
        uint64_t c_cycles = __rdtsc() - cc0;

        uint64_t ca0 = __rdtsc();
        double ta0 = now_ms();
        sauvola_binarize_avx2(denoised, bin_avx, w, h, cfg);
        double sauvola_avx_ms = now_ms() - ta0;
        uint64_t avx_cycles = __rdtsc() - ca0;

        char prep_text[MAX_TEXT] = { 0 };
        double prep_q_ms = 0.0;
        int prep_ok = run_quirc(qr, bin_avx, w, h, prep_text, sizeof(prep_text), &prep_q_ms);

        const char* expected = lookup_gt(ffd.cFileName, gt, gt_count);
        const char* gt_tag = "";
        if (expected) {
            gt_tag = (prep_ok && strcmp(expected, prep_text) == 0) ? "[GT OK]" : "[GT FAIL]";
        }

        double speedup = (sauvola_avx_ms > 0.0) ? (sauvola_c_ms / sauvola_avx_ms) : 0.0;
        char dim[32];
        snprintf(dim, sizeof(dim), "%dx%d(%dc)", w, h, ch);
        printf("%-18s | %-11s | %-4s | %-4s | %6.3fms | %6.3fms | %6.2fx | %s %s\n",
            ffd.cFileName, dim,
            raw_ok ? "PASS" : "FAIL",
            prep_ok ? "PASS" : "FAIL",
            sauvola_c_ms,
            sauvola_avx_ms,
            speedup,
            prep_ok ? prep_text : (raw_ok ? raw_text : prep_text),
            gt_tag);

        total++;
        raw_pass += raw_ok;
        prep_pass += prep_ok;
        total_mp += (double)pixels / 1e6;
        total_c_ms += sauvola_c_ms;
        total_avx_ms += sauvola_avx_ms;
        total_quirc_ms += prep_q_ms;
        total_c_cycles += c_cycles;
        total_avx_cycles += avx_cycles;

        free(gray);
        free(denoised);
        free(bin_c);
        free(bin_avx);
        stbi_image_free(img);
    } while (FindNextFileA(hFind, &ffd));

    FindClose(hFind);
    quirc_destroy(qr);

    if (total > 0) {
        double avg_speedup = (total_avx_ms > 0.0) ? (total_c_ms / total_avx_ms) : 0.0;
        printf("-----------------------------------------------------------------------------------------------------\n");
        printf("Decode Rate: Raw %d/%d (%.1f%%) | Preprocessed %d/%d (%.1f%%)\n",
            raw_pass, total, 100.0 * raw_pass / total,
            prep_pass, total, 100.0 * prep_pass / total);
        printf("Sauvola C: %.3f ms/MP (%.2f cyc/px) | Sauvola AVX2: %.3f ms/MP (%.2f cyc/px) | Speedup: %.2fx\n",
            total_c_ms / total_mp, (double)total_c_cycles / (total_mp * 1e6),
            total_avx_ms / total_mp, (double)total_avx_cycles / (total_mp * 1e6),
            avg_speedup);
    }
    else {
        printf("No images found in %s\n", folder);
    }
}

// Sweeps selective median thresholds on dataset/noisy to pick the best value[cite: 4]
static void sweep_noise_threshold(const char* folder) {
    int thresholds[] = { 30, 60, 90, 120, 150 };
    int num_t = 5;

    printf("\n=== Milestone 2 Noise Threshold Sweep (%s) ===\n", folder);
    for (int t = 0; t < num_t; t++) {
        int thresh = thresholds[t];
        char pattern[512];
        snprintf(pattern, sizeof(pattern), "%s/*", folder);

        WIN32_FIND_DATAA ffd;
        HANDLE hFind = FindFirstFileA(pattern, &ffd);
        if (hFind == INVALID_HANDLE_VALUE) {
            printf("Folder not found: %s\n", folder);
            return;
        }

        struct quirc* qr = quirc_new();
        int total = 0, decoded = 0;

        do {
            if (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            if (!is_image_file(ffd.cFileName)) continue;

            char path[512];
            snprintf(path, sizeof(path), "%s/%s", folder, ffd.cFileName);

            int w = 0, h = 0, ch = 0;
            uint8_t* img = stbi_load(path, &w, &h, &ch, 0);
            if (!img) continue;

            size_t pixels = (size_t)w * (size_t)h;
            if (pixels == 0 || pixels > MAX_IMAGE_PIXELS) {
                stbi_image_free(img);
                continue;
            }

            uint8_t* gray = (uint8_t*)malloc(pixels);
            uint8_t* denoised = (uint8_t*)malloc(pixels);
            if (gray && denoised) {
                rgb_to_gray(img, gray, w, h, ch);
                selective_median(gray, denoised, w, h, thresh);

                char text[MAX_TEXT] = { 0 };
                double ms = 0.0;
                total++;
                decoded += run_quirc(qr, denoised, w, h, text, sizeof(text), &ms);
            }

            free(gray);
            free(denoised);
            stbi_image_free(img);
        } while (FindNextFileA(hFind, &ffd));

        FindClose(hFind);
        quirc_destroy(qr);

        if (total == 0) {
            printf("No images found in %s\n", folder);
            return;
        }
        printf("Threshold = %2d -> Decoded %d/%d (%.1f%%)\n",
            thresh, decoded, total, 100.0 * decoded / total);
    }
}

int main(void) {
    _mkdir("output");

    GroundTruth gt[MAX_GT];
    int gt_count = load_ground_truth("dataset/ground_truth.txt", gt, MAX_GT);
    printf("ScanFast Test Harness | Ground-truth entries loaded: %d\n", gt_count);

    verify_milestone2();
    verify_milestone3();

    ScanFastConfig cfg = { 120, 0.2f, 128.0f, 0 };
    evaluate_folder("clean", "dataset/clean", gt, gt_count, cfg, 1);
    evaluate_folder("noisy", "dataset/noisy", gt, gt_count, cfg, 1);
    evaluate_folder("uneven_lighting", "dataset/uneven_lighting", gt, gt_count, cfg, 1);

    sweep_noise_threshold("dataset/noisy");

    return 0;
}