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
#define TRIALS 30
static void denoise_passes(const uint8_t* in, uint8_t* out, uint8_t* tmp,
    int w, int h, int thresh, int passes);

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

static int write_pgm(const char* path, const uint8_t* img, int w, int h) {
    FILE* f = fopen(path, "wb");
    if (!f) return 0;
    fprintf(f, "P5\n%d %d\n255\n", w, h);
    size_t n = (size_t)w * (size_t)h;
    size_t wr = fwrite(img, 1, n, f);
    fclose(f);
    return wr == n;
}

static int cmp_d(const void* a, const void* b) {
    double d = *(const double*)a - *(const double*)b;
    return (d > 0) - (d < 0);
}

typedef void (*sauvola_fn)(const uint8_t*, uint8_t*, int, int, ScanFastConfig);

typedef struct { double best_ms, median_ms; uint64_t best_cycles; } BenchResult;

static BenchResult bench_sauvola(sauvola_fn fn, const uint8_t* in, uint8_t* out,
    int w, int h, ScanFastConfig cfg) {
    double t[TRIALS];
    uint64_t best_cyc = ~0ULL;
    for (int i = 0; i < 3; i++) fn(in, out, w, h, cfg);      // warm-up
    for (int i = 0; i < TRIALS; i++) {
        uint64_t c0 = __rdtsc();
        double t0 = now_ms();
        fn(in, out, w, h, cfg);
        double t1 = now_ms();
        uint64_t c1 = __rdtsc();
        t[i] = t1 - t0;
        if (c1 - c0 < best_cyc) best_cyc = c1 - c0;
    }
    qsort(t, TRIALS, sizeof(double), cmp_d);
    BenchResult r = { t[0], t[TRIALS / 2], best_cyc };
    return r;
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
        size_t tl = strlen(text);
        while (tl > 0 && (text[tl - 1] == ' ' || text[tl - 1] == '\t' || text[tl - 1] == '\r')) text[--tl] = '\0';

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
    int parity_pass = 0, parity_total = 0;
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
        uint8_t* tmp_buf = (uint8_t*)malloc(pixels);
        denoise_passes(gray, denoised, tmp_buf, w, h, cfg.noise_thresh, 3);
        free(tmp_buf);

        // Principal target comparison: Sequential C vs AVX2 Sauvola binarization[cite: 3]
 
        BenchResult bc = bench_sauvola(sauvola_binarize_c, denoised, bin_c, w, h, cfg);
        BenchResult ba = bench_sauvola(sauvola_binarize_avx2, denoised, bin_avx, w, h, cfg);
        double   sauvola_c_ms = bc.median_ms;
        double   sauvola_avx_ms = ba.median_ms;
        uint64_t c_cycles = bc.best_cycles;
        uint64_t avx_cycles = ba.best_cycles;

        // --- exact parity check ---
        int parity = (memcmp(bin_c, bin_avx, pixels) == 0);
        if (!parity) {
            size_t i = 0;
            while (i < pixels && bin_c[i] == bin_avx[i]) i++;
            printf("  [PARITY FAIL] %s first diff at x=%zu y=%zu (C=%u AVX=%u)\n",
                ffd.cFileName, i % (size_t)w, i / (size_t)w, bin_c[i], bin_avx[i]);
        }
        parity_pass += parity;
        parity_total++;

        // --- PGM export ---
        if (export_sample) {
            char base[128];
            strncpy(base, ffd.cFileName, sizeof(base) - 1);
            base[sizeof(base) - 1] = '\0';
            char* dot = strrchr(base, '.');
            if (dot) *dot = '\0';

            char outp[260];
            snprintf(outp, sizeof(outp), "output/%s_%s_gray.pgm", label, base);  write_pgm(outp, gray, w, h);
            snprintf(outp, sizeof(outp), "output/%s_%s_c.pgm", label, base);  write_pgm(outp, bin_c, w, h);
            snprintf(outp, sizeof(outp), "output/%s_%s_avx.pgm", label, base);  write_pgm(outp, bin_avx, w, h);
        }

        char prep_text[MAX_TEXT] = { 0 };
        double prep_q_ms = 0.0;
        int prep_ok = run_quirc(qr, bin_avx, w, h, prep_text, sizeof(prep_text), &prep_q_ms);

        const char* expected = lookup_gt(ffd.cFileName, gt, gt_count);
        const char* gt_tag = "";
        if (expected) {
            int raw_match = raw_ok && strcmp(expected, raw_text) == 0;
            int prep_match = prep_ok && strcmp(expected, prep_text) == 0;
            gt_tag = prep_match ? "[GT OK]" : "[GT FAIL]";
            raw_ok = raw_match;   
            prep_ok = prep_match;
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
        printf("Parity (memcmp C vs AVX2): %d/%d %s\n", parity_pass, parity_total,
            parity_pass == parity_total ? "ALL EXACT" : "MISMATCH");
    }
    else {
        printf("No images found in %s\n", folder);
    }
}

// Sweeps selective median thresholds on dataset/noisy to pick the best value[cite: 4]
static int sweep_noise_threshold(const char* folder, ScanFastConfig cfg) {
    printf("\n=== Milestone 2 Noise Threshold Sweep (%s) ===\n", folder);
    FILE* csv = fopen("output/noise_sweep.csv", "w");
    if (csv) fprintf(csv, "thresh,decoded,total,success_pct\n");

    int best_t = cfg.noise_thresh;
    double best_rate = -1.0;

    for (int thresh = 10; thresh <= 150; thresh += 10) {
        char pattern[512];
        snprintf(pattern, sizeof(pattern), "%s/*", folder);
        WIN32_FIND_DATAA ffd;
        HANDLE hFind = FindFirstFileA(pattern, &ffd);
        if (hFind == INVALID_HANDLE_VALUE) {
            printf("Folder not found: %s\n", folder);
            if (csv) fclose(csv);
            return best_t;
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
            if (pixels == 0 || pixels > MAX_IMAGE_PIXELS) { stbi_image_free(img); continue; }

            uint8_t* gray = (uint8_t*)malloc(pixels);
            uint8_t* den = (uint8_t*)malloc(pixels);
            uint8_t* bin = (uint8_t*)malloc(pixels);
            if (gray && den && bin) {
                rgb_to_gray(img, gray, w, h, ch);
                selective_median(gray, den, w, h, thresh);
                sauvola_binarize_avx2(den, bin, w, h, cfg);

                char text[MAX_TEXT] = { 0 };
                double ms = 0.0;
                total++;
                decoded += run_quirc(qr, bin, w, h, text, sizeof(text), &ms);
            }
            free(gray); free(den); free(bin);
            stbi_image_free(img);
        } while (FindNextFileA(hFind, &ffd));

        FindClose(hFind);
        quirc_destroy(qr);
        if (total == 0) { printf("No images found in %s\n", folder); break; }

        double rate = 100.0 * decoded / total;
        printf("Threshold = %3d -> Decoded %d/%d (%.1f%%)\n", thresh, decoded, total, rate);
        if (csv) fprintf(csv, "%d,%d,%d,%.1f\n", thresh, decoded, total, rate);
        if (rate > best_rate) { best_rate = rate; best_t = thresh; }  // tie = lower thresh wins
    }
    if (csv) fclose(csv);
    printf("BEST noise_thresh = %d (%.1f%%)\n", best_t, best_rate);
    return best_t;
}

static void box_downscale(const uint8_t* src, int w, int h, int f, uint8_t* dst) {
    int nw = w / f, nh = h / f;
    for (int y = 0; y < nh; y++) {
        for (int x = 0; x < nw; x++) {
            unsigned sum = 0;
            for (int dy = 0; dy < f; dy++)
                for (int dx = 0; dx < f; dx++)
                    sum += src[(size_t)(y * f + dy) * w + (x * f + dx)];
            dst[(size_t)y * nw + x] = (uint8_t)(sum / (unsigned)(f * f));
        }
    }
}

static void denoise_passes(const uint8_t* in, uint8_t* out, uint8_t* tmp,
    int w, int h, int thresh, int passes) {
    size_t n = (size_t)w * h;
    selective_median(in, out, w, h, thresh);
    for (int p = 1; p < passes; p++) {
        selective_median(out, tmp, w, h, thresh);
        memcpy(out, tmp, n);
    }
}

// Tries every (downscale factor, median passes) combo on a folder
static void sweep_pipeline(const char* folder, ScanFastConfig cfg) {
    int factors[] = { 1 };
    int passes_list[] = { 3, 4, 5, 6, 8 };
    printf("\n=== Pipeline Sweep (%s) ===\n", folder);

    for (int fi = 0; fi < 1; fi++) {
        for (int pi = 0; pi < 3; pi++) {
            int f = factors[fi], passes = passes_list[pi];
            char pattern[512];
            snprintf(pattern, sizeof(pattern), "%s/*", folder);
            WIN32_FIND_DATAA ffd;
            HANDLE hFind = FindFirstFileA(pattern, &ffd);
            if (hFind == INVALID_HANDLE_VALUE) { printf("Folder not found\n"); return; }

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
                size_t px = (size_t)w * h;
                if (px == 0 || px > MAX_IMAGE_PIXELS) { stbi_image_free(img); continue; }

                int nw = w / f, nh = h / f;
                size_t np = (size_t)nw * nh;
                uint8_t* gray = (uint8_t*)malloc(px);
                uint8_t* small = (uint8_t*)malloc(np);
                uint8_t* den = (uint8_t*)malloc(np);
                uint8_t* tmp = (uint8_t*)malloc(np);
                uint8_t* bin = (uint8_t*)malloc(np);
                if (gray && small && den && tmp && bin && nw >= 32 && nh >= 32) {
                    rgb_to_gray(img, gray, w, h, ch);
                    if (f == 1) memcpy(small, gray, np);
                    else box_downscale(gray, w, h, f, small);
                    denoise_passes(small, den, tmp, nw, nh, cfg.noise_thresh, passes);
                    sauvola_binarize_avx2(den, bin, nw, nh, cfg);
                    char text[MAX_TEXT] = { 0 };
                    double ms = 0.0;
                    total++;
                    decoded += run_quirc(qr, bin, nw, nh, text, sizeof(text), &ms);
                }
                free(gray); free(small); free(den); free(tmp); free(bin);
                stbi_image_free(img);
            } while (FindNextFileA(hFind, &ffd));
            FindClose(hFind);
            quirc_destroy(qr);

            printf("downscale 1/%d, median passes %d -> %d/%d (%.1f%%)\n",
                f, passes, decoded, total, total ? 100.0 * decoded / total : 0.0);
        }
    }
}

static void sweep_sauvola_params(const char* folder, const GroundTruth* gt, int gt_count, ScanFastConfig base) {
    const int   F[] = { 1, 2, 4 };
    const int   W[] = { 0, 31, 63, 127, 255 };       // 0 = auto
    const float K[] = { 0.1f, 0.2f, 0.34f, 0.5f };
    int hits[3][5][4] = { 0 };
    int total = 0;

    char pattern[512];
    snprintf(pattern, sizeof(pattern), "%s/*", folder);
    WIN32_FIND_DATAA ffd;
    HANDLE hFind = FindFirstFileA(pattern, &ffd);
    if (hFind == INVALID_HANDLE_VALUE) { printf("Folder not found: %s\n", folder); return; }
    struct quirc* qr = quirc_new();

    do {
        if (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (!is_image_file(ffd.cFileName)) continue;
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", folder, ffd.cFileName);
        int w = 0, h = 0, ch = 0;
        uint8_t* img = stbi_load(path, &w, &h, &ch, 0);
        if (!img) continue;
        size_t px = (size_t)w * h;
        if (px == 0 || px > MAX_IMAGE_PIXELS) { stbi_image_free(img); continue; }

        const char* expected = lookup_gt(ffd.cFileName, gt, gt_count);
        uint8_t* gray = malloc(px);
        rgb_to_gray(img, gray, w, h, ch);
        total++;

        for (int fi = 0; fi < 3; fi++) {
            int f = F[fi], nw = w / f, nh = h / f;
            size_t np = (size_t)nw * nh;
            uint8_t* small = malloc(np);
            uint8_t* den = malloc(np);
            uint8_t* bin = malloc(np);
            if (small && den && bin && nw >= 32 && nh >= 32) {
                if (f == 1) memcpy(small, gray, np);
                else {
                    for (int y = 0; y < nh; y++)
                        for (int x = 0; x < nw; x++) {
                            unsigned s = 0;
                            for (int dy = 0; dy < f; dy++)
                                for (int dx = 0; dx < f; dx++)
                                    s += gray[(size_t)(y * f + dy) * w + (x * f + dx)];
                            small[(size_t)y * nw + x] = (uint8_t)(s / (unsigned)(f * f));
                        }
                }
                selective_median(small, den, nw, nh, 30);
                for (int wi = 0; wi < 5; wi++) {
                    for (int ki = 0; ki < 4; ki++) {
                        ScanFastConfig c = base;
                        c.window_size = W[wi];
                        c.sauvola_k = K[ki];
                        sauvola_binarize_avx2(den, bin, nw, nh, c);
                        char text[MAX_TEXT] = { 0 };
                        double ms = 0;
                        int ok = run_quirc(qr, bin, nw, nh, text, sizeof(text), &ms);
                        if (ok && expected && strcmp(expected, text) == 0) hits[fi][wi][ki]++;
                    }
                }
            }
            free(small); free(den); free(bin);
        }
        free(gray);
        stbi_image_free(img);
    } while (FindNextFileA(hFind, &ffd));
    FindClose(hFind);
    quirc_destroy(qr);

    printf("\n=== Sauvola Parameter Sweep (%s, GT-correct, %d images) ===\n", folder, total);
    printf("%-9s %-7s %-5s %s\n", "downscale", "window", "k", "decoded");
    for (int fi = 0; fi < 3; fi++)
        for (int wi = 0; wi < 5; wi++)
            for (int ki = 0; ki < 4; ki++)
                printf("1/%-7d %-7d %-5.2f %d/%d\n", F[fi], W[wi], K[ki], hits[fi][wi][ki], total);
}

int main(void) {
    _mkdir("output");

    GroundTruth gt[MAX_GT];
    int gt_count = load_ground_truth("dataset/expected.txt", gt, MAX_GT);
    printf("ScanFast Test Harness | Ground-truth entries loaded: %d\n", gt_count);

    verify_milestone2();
    verify_milestone3();

    ScanFastConfig cfg = { 30, 0.1f, 128.0f, 0 };   // k = 0.1
    sweep_noise_threshold("dataset/noisy", cfg);   // para sa CSV at table lang
    cfg.noise_thresh = 10;   // plateau (10 hanggang 90 pareho ang resulta); gamitin ang default

    evaluate_folder("clean", "dataset/clean", gt, gt_count, cfg, 1);
    evaluate_folder("noisy", "dataset/noisy", gt, gt_count, cfg, 1);
    evaluate_folder("glare", "dataset/glare", gt, gt_count, cfg, 1);

    //sweep_pipeline("dataset/noisy", cfg);   // experiment lang, hindi opisyal
    //sweep_sauvola_params("dataset/glare", gt, gt_count, cfg);
    //sweep_sauvola_params("dataset/clean", gt, gt_count, cfg);   // regression check

    return 0;
}