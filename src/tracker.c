/*
 * This file is part of the astrovideoguideNG project.
 * Copyright 2026 Edward V. Emelianov <edward.emelianoff@gmail.com>.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <usefull_macros.h>

#ifdef HAVE_SEP
#include <sep.h>
#endif

#include "tracker.h"

#define SLIT_FLEXURE_ALPHA   0.05   // Slow IIR weight for slit flexure update in off-axis mode
#define SLIT_FLEXURE_PERIOD  5.0    // Seconds between slow slit-jaw flexure checks
#define FWHM_UPDATE_PERIOD   3.0    // Seconds between seeing FWHM updates on off-axis star

typedef struct {
    bool acquired;
    double ref_x;               // Locked reference X on sensor (full-frame px)
    double ref_y;               // Locked reference Y on sensor (full-frame px)
    double pred_x;              // Predicted target X for next ROI placement
    double pred_y;              // Predicted target Y for next ROI placement

    // Off-axis star state (used in GUIDE_MODE_SLIT_OFFAXIS)
    bool has_offaxis;
    double off_ref_x;
    double off_ref_y;
    double off_pred_x;
    double off_pred_y;
    double flexure_dx_px;       // Slow drift offset between off-axis star and slit
    double flexure_dy_px;
    double last_flexure_t;
    double last_fwhm_t;

    // Current seeing & profile parameters
    double fwhm_px;             // Current seeing FWHM in unbinned pixels
    double beta;                // Moffat beta parameter
    double last_amp;            // Last fitted peak amplitude (ADU)

    // Reusable scratch buffers for binned ROI and slit mask
    float *bin_buf;
    uint8_t *mask_buf;
    size_t scratch_cap;
} tracker_state_t;

static tracker_state_t TS = {0};

static int cmp_float(const void *a, const void *b) {
    float fa = *(const float *)a;
    float fb = *(const float *)b;
    return (fa > fb) - (fa < fb);
}

static int cmp_star_flux_desc(const void *a, const void *b) {
    const detected_star_t *sa = (const detected_star_t *)a;
    const detected_star_t *sb = (const detected_star_t *)b;
    return (sb->flux > sa->flux) - (sb->flux < sa->flux);
}

// Check if full-frame pixel (x, y) falls inside the spectrograph slit mask
static inline bool is_pixel_on_slit(double x, double y) {
    if (G.slit_x0 < 0.0 || G.slit_width <= 0.0) return false;
    double slit_center = G.slit_x0 + G.slit_slope * y;
    return fabs(x - slit_center) <= (0.5 * G.slit_width);
}

// Fast subsampled median and MAD-based sigma estimation
static void estimate_bg_rms(const float *img, int w, int h, double *bg_out, double *rms_out) {
    int step = 1;
    size_t total = (size_t)w * (size_t)h;
    if (total > 262144) {
        step = (int)sqrt((double)total / 131072.0);
        if (step < 1) step = 1;
    }

    size_t max_samples = ((size_t)w / step + 1) * ((size_t)h / step + 1);
    float *samples = malloc(max_samples * sizeof(float));
    if (!samples) {
        *bg_out = 0.0;
        *rms_out = 1.0;
        return;
    }

    size_t n = 0;
    for (int y = 0; y < h; y += step) {
        const float *row = img + (size_t)y * (size_t)w;
        for (int x = 0; x < w; x += step) {
            if (G.mode != GUIDE_MODE_FREE && is_pixel_on_slit((double)x, (double)y)) continue;
            samples[n++] = row[x];
        }
    }

    if (n == 0) {
        free(samples);
        *bg_out = 0.0;
        *rms_out = 1.0;
        return;
    }

    qsort(samples, n, sizeof(float), cmp_float);
    float med = samples[n / 2];

    for (size_t i = 0; i < n; i++) {
        samples[i] = fabsf(samples[i] - med);
    }
    qsort(samples, n, sizeof(float), cmp_float);
    float mad = samples[n / 2];

    free(samples);
    *bg_out = (double)med;
    *rms_out = (mad > 1e-6f) ? (1.4826 * (double)mad) : 1.0;
}

// Ensure scratch buffers can hold at least n_px elements
static bool ensure_scratch(size_t n_px) {
    if (TS.scratch_cap >= n_px) return true;
    float *nb = realloc(TS.bin_buf, n_px * sizeof(float));
    uint8_t *nm = realloc(TS.mask_buf, n_px * sizeof(uint8_t));
    if (!nb || !nm) {
        free(nb);
        free(nm);
        return false;
    }
    TS.bin_buf = nb;
    TS.mask_buf = nm;
    TS.scratch_cap = n_px;
    return true;
}

// 3x3 Gaussian elimination with partial pivoting
static bool solve_3x3(double A[3][3], double b[3], double x[3]) {
    for (int i = 0; i < 3; i++) {
        int max_row = i;
        for (int k = i + 1; k < 3; k++) {
            if (fabs(A[k][i]) > fabs(A[max_row][i])) max_row = k;
        }
        if (fabs(A[max_row][i]) < 1e-12) return false;
        for (int k = i; k < 3; k++) {
            double t = A[max_row][k]; A[max_row][k] = A[i][k]; A[i][k] = t;
        }
        double tb = b[max_row]; b[max_row] = b[i]; b[i] = tb;
        for (int k = i + 1; k < 3; k++) {
            double f = A[k][i] / A[i][i];
            for (int j = i; j < 3; j++) A[k][j] -= f * A[i][j];
            b[k] -= f * b[i];
        }
    }
    for (int i = 2; i >= 0; i--) {
        double s = b[i];
        for (int j = i + 1; j < 3; j++) s -= A[i][j] * x[j];
        x[i] = s / A[i][i];
    }
    return true;
}

// Evaluate 2D Moffat residuals and normal equations over valid mask pixels
static double eval_moffat_lm(
    const float *roi, const uint8_t *mask, int w, int h,
    double xc, double yc, double amp, double inv_alpha2, double beta, double bg,
    double JtJ[3][3], double Jtr[3], double *valid_flux_out
    ) {
    memset(JtJ, 0, sizeof(double) * 9);
    memset(Jtr, 0, sizeof(double) * 3);
    double chi2 = 0.0, flux_sum = 0.0;

    for (int y = 0; y < h; y++) {
        double dy = (double)y - yc;
        double dy2 = dy * dy;
        int row_off = y * w;
        for (int x = 0; x < w; x++) {
            int idx = row_off + x;
            if (mask && !mask[idx]) continue;

            double dx = (double)x - xc;
            double u = 1.0 + (dx * dx + dy2) * inv_alpha2;
            double m = pow(u, -beta);
            double obs = (double)roi[idx];
            double res = obs - (bg + amp * m);

            chi2 += res * res;
            flux_sum += (obs - bg);

            double c = 2.0 * amp * beta * inv_alpha2 * pow(u, -beta - 1.0);
            double J0 = c * dx, J1 = c * dy, J2 = m;

            JtJ[0][0] += J0 * J0; JtJ[0][1] += J0 * J1; JtJ[0][2] += J0 * J2;
            JtJ[1][1] += J1 * J1; JtJ[1][2] += J1 * J2;
            JtJ[2][2] += J2 * J2;
            Jtr[0] += J0 * res;   Jtr[1] += J1 * res;   Jtr[2] += J2 * res;
        }
    }
    JtJ[1][0] = JtJ[0][1];
    JtJ[2][0] = JtJ[0][2];
    JtJ[2][1] = JtJ[1][2];
    if (valid_flux_out) *valid_flux_out = flux_sum;
    return chi2;
}

// Adaptive binning + masked 2D Moffat Levenberg-Marquardt centroiding on a ROI
static bool fit_roi_moffat(
    const float *roi, int w, int h, int roi_x0, int roi_y0,
    bool apply_slit_mask, double bg, double rms,
    double init_x_full, double init_y_full,
    double *out_x_full, double *out_y_full, double *out_snr, bool *deadband
    ) {
    if (deadband) *deadband = false;

    // Choose binning factor k so effective FWHM is ~5 pixels (crucial for BTA N2 scale)
    int k = (int)floor(TS.fwhm_px / 5.0);
    if (k < 1) k = 1;
    if (k > 16) k = 16;

    int bw = w / k;
    int bh = h / k;
    if (bw < 6 || bh < 6) {
        k = 1;
        bw = w;
        bh = h;
    }

    if (!ensure_scratch((size_t)bw * (size_t)bh)){
        DBG("!ensure_scratch()");
        return false;
    }

    int valid_px = 0;
    for (int by = 0; by < bh; by++) {
        for (int bx = 0; bx < bw; bx++) {
            double sum = 0.0;
            bool ok = true;
            for (int sy = 0; sy < k; sy++) {
                int py = by * k + sy;
                const float *row = roi + (size_t)py * (size_t)w;
                for (int sx = 0; sx < k; sx++) {
                    int px = bx * k + sx;
                    if (apply_slit_mask && is_pixel_on_slit((double)(roi_x0 + px), (double)(roi_y0 + py))) {
                        ok = false;
                    }
                    sum += (double)row[px];
                }
            }
            int bidx = by * bw + bx;
            TS.bin_buf[bidx] = (float)(sum / (double)(k * k));
            TS.mask_buf[bidx] = ok ? 1 : 0;
            if (ok) valid_px++;
        }
    }

    double b_bg = bg;
    double b_rms = rms / (double)k;
    double b_fwhm = TS.fwhm_px / (double)k;
    double beta = (TS.beta > 1.0) ? TS.beta : 2.5;
    double alpha = b_fwhm / (2.0 * sqrt(pow(2.0, 1.0 / beta) - 1.0));
    double inv_alpha2 = 1.0 / (alpha * alpha);

    double xc = (init_x_full - (double)roi_x0 - 0.5 * (k - 1)) / (double)k;
    double yc = (init_y_full - (double)roi_y0 - 0.5 * (k - 1)) / (double)k;
    if (xc < 1.0 || xc >= bw - 1.0) xc = 0.5 * bw;
    if (yc < 1.0 || yc >= bh - 1.0) yc = 0.5 * bh;

    double max_val = 0.0;
    for (int i = 0; i < bw * bh; i++) {
        if (TS.mask_buf[i] && (double)TS.bin_buf[i] - b_bg > max_val) {
            max_val = (double)TS.bin_buf[i] - b_bg;
        }
    }
    double amp = (TS.last_amp > 10.0) ? TS.last_amp : (max_val > 10.0 ? max_val : 100.0);

    double JtJ[3][3], Jtr[3], valid_flux = 0.0;
    double chi2 = eval_moffat_lm(TS.bin_buf, TS.mask_buf, bw, bh, xc, yc, amp, inv_alpha2, beta, b_bg, JtJ, Jtr, &valid_flux);

    double snr = (valid_px > 0 && b_rms > 0.0) ? (valid_flux / (b_rms * sqrt((double)valid_px))) : 0.0;
    if (out_snr) *out_snr = snr;

    // Deadband protection: if star fell completely into the slit and jaw SNR is below threshold
    if (apply_slit_mask && snr < G.min_slit_snr) {
        if (deadband) *deadband = true;
        DBG("Star fully inside the slit?");
        return false;
    }
    if (!apply_slit_mask && snr < 1.0) {
        DBG("SNR too low: %g = %g / (%g * %g)", snr, valid_flux, b_rms, sqrt((double)valid_px));
        return false;
    }

    double lambda = 1e-3;
    bool converged = false;
    for (int iter = 0; iter < 15; iter++) {
        double A[3][3], b[3], delta[3];
        for (int i = 0; i < 3; i++) {
            b[i] = Jtr[i];
            for (int j = 0; j < 3; j++) A[i][j] = JtJ[i][j];
            A[i][i] *= (1.0 + lambda);
        }
        if (!solve_3x3(A, b, delta)) {
            lambda *= 10.0;
            continue;
        }
        double n_xc = xc + delta[0];
        double n_yc = yc + delta[1];
        double n_amp = amp + delta[2];
        if (n_xc < 0.0 || n_xc >= bw || n_yc < 0.0 || n_yc >= bh || n_amp <= 0.0) {
            lambda *= 10.0;
            continue;
        }
        double n_JtJ[3][3], n_Jtr[3];
        double n_chi2 = eval_moffat_lm(TS.bin_buf, TS.mask_buf, bw, bh, n_xc, n_yc, n_amp, inv_alpha2, beta, b_bg, n_JtJ, n_Jtr, NULL);
        if (n_chi2 < chi2) {
            xc = n_xc; yc = n_yc; amp = n_amp; chi2 = n_chi2;
            memcpy(JtJ, n_JtJ, sizeof(JtJ));
            memcpy(Jtr, n_Jtr, sizeof(Jtr));
            lambda *= 0.2;
            if (hypot(delta[0], delta[1]) < 5e-3) {
                converged = true;
                break;
            }
        } else {
            lambda *= 10.0;
        }
    }
    if (!converged && hypot(xc - 0.5 * bw, yc - 0.5 * bh) > 0.45 * bw) {
        DBG("Converged=%d, hypot=%g, 0.45bw=%g", converged, hypot(xc - 0.5 * bw, yc - 0.5 * bh), 0.45 * bw);
        return false;
    }
    TS.last_amp = amp;
    *out_x_full = (double)roi_x0 + xc * (double)k + 0.5 * (k - 1);
    *out_y_full = (double)roi_y0 + yc * (double)k + 0.5 * (k - 1);
    return true;
}

// Estimate star FWHM from 2nd central brightness moments inside a small aperture
static double measure_local_fwhm(const float *img, int w, int h, double cx, double cy, double bg) {
    int r = (int)ceil(TS.fwhm_px * 1.5);
    if (r < 6) r = 6;
    if (r > 64) r = 64;
    int x0 = (int)floor(cx) - r; if (x0 < 0) x0 = 0;
    int y0 = (int)floor(cy) - r; if (y0 < 0) y0 = 0;
    int x1 = (int)ceil(cx) + r; if (x1 >= w) x1 = w - 1;
    int y1 = (int)ceil(cy) + r; if (y1 >= h) y1 = h - 1;
    double sum_i = 0.0, sum_r2 = 0.0;
    for (int y = y0; y <= y1; y++) {
        double dy = (double)y - cy;
        const float *row = img + (size_t)y * (size_t)w;
        for (int x = x0; x <= x1; x++) {
            double dx = (double)x - cx;
            double r2 = dx * dx + dy * dy;
            if (r2 > (double)(r * r)) continue;
            double v = (double)row[x] - bg;
            if (v > 0.0) {
                sum_i += v;
                sum_r2 += v * r2;
            }
        }
    }
    if (sum_i <= 0.0) return TS.fwhm_px;
    double sigma = sqrt(sum_r2 / (2.0 * sum_i));
    double fwhm = 2.3548 * sigma;
    return (fwhm >= 1.5 && fwhm <= 200.0) ? fwhm : TS.fwhm_px;
}

// Detect stars in full frame (uses SEP if compiled with HAVE_SEP, otherwise fast binned peak-finder)
static int detect_stars_internal(
    const float *img, int w, int h, double _U_ bg, double rms,
    detected_star_t *stars, int max_stars
    ) {
    int count = 0;
#ifdef HAVE_SEP
    sep_image im = {
        .data = (void *)img,
        .noise = NULL,
        .mask = NULL,
        .segmap = NULL,
        .dtype = SEP_TFLOAT,
        .ndtype = 0,
        .mdtype = 0,
        .sdtype = 0,
        .w = w,
        .h = h,
        .noiseval = rms,
        .noise_type = SEP_NOISE_STDDEV,
        .gain = 1.0,
        .maskthresh = 0.0
    };
    sep_bkg *bkg = NULL;
    if (sep_background(&im, 128, 128, 3, 3, 0.0, &bkg) == 0 && bkg) {
        float *sub = malloc((size_t)w * (size_t)h * sizeof(float));
        if (sub) {
            memcpy(sub, img, (size_t)w * (size_t)h * sizeof(float));
            if (sep_bkg_subarray(bkg, sub, SEP_TFLOAT) == 0) {
                im.data
                    = sub;
                sep_catalog *cat = NULL;
                int minarea = (int)fmax(5.0, 0.25 * M_PI * TS.fwhm_px * TS.fwhm_px);
                if (sep_extract(&im, 5.0 * rms, SEP_THRESH_ABS, minarea, NULL, 0, 0,
                                SEP_FILTER_CONV, 32, 0.005, 1, 1.0, &cat) == 0 && cat) {
                    for (int i = 0; i < cat->nobj && count < max_stars; i++) {
                        stars[count].x = cat->x[i];
                        stars[count].y = cat->y[i];
                        stars[count].flux = cat->flux[i];
                        stars[count].peak = cat->peak[i];
                        stars[count].fwhm_px = 2.0 * sqrt(cat->a[i] * cat->b[i]) * 2.3548;
                        stars[count].snr = (rms > 0.0) ? (cat->peak[i] / rms) : 0.0;
                        stars[count].on_slit = is_pixel_on_slit(cat->x[i], cat->y[i]);
                        count++;
                    }
                    sep_catalog_free(cat);
                }
            }
            free(sub);
        }
        sep_bkg_free(bkg);
    }
#else
    // Fast binned local-maxima detector + first-moment centroiding
    int step = (int)fmax(1.0, floor(TS.fwhm_px / 3.0));
    int bw = w / step;
    int bh = h / step;
    float *grid = calloc((size_t)bw * (size_t)bh, sizeof(float));
    if (!grid) return 0;
    for (int by = 0; by < bh; by++) {
        for (int bx = 0; bx < bw; bx++) {
            double s = 0.0;
            for (int sy = 0; sy < step; sy++) {
                const float *row = img + (size_t)(by * step + sy) * (size_t)w + bx * step;
                for (int sx = 0; sx < step; sx++) s += row[sx];
            }
            grid[by * bw + bx] = (float)(s / (step * step));
        }
    }
    double thresh = bg + 5.0 * (rms / step);
    int win = (int)ceil(TS.fwhm_px * 1.5);
    if (win < 5) win = 5;
    for (int by = 2; by < bh - 2 && count < max_stars; by++) {
        for (int bx = 2; bx < bw - 2 && count < max_stars; bx++) {
            float v = grid[by * bw + bx];
            if (v < thresh) continue;
            bool is_max = true;
            for (int dy = -2; dy <= 2 && is_max; dy++) {
                for (int dx = -2; dx <= 2; dx++) {
                    if (dx == 0 && dy == 0) continue;
                    if (grid[(by + dy) * bw + (bx + dx)] > v) { is_max = false; break; }
                }
            }
            if (!is_max) continue;
            double cx0 = (bx + 0.5) * step;
            double cy0 = (by + 0.5) * step;
            int x0 = (int)fmax(0, cx0 - win), x1 = (int)fmin(w - 1, cx0 + win);
            int y0 = (int)fmax(0, cy0 - win), y1 = (int)fmin(h - 1, cy0 + win);
            double sx = 0.0, sy = 0.0, sf = 0.0, pk = 0.0;
            for (int y = y0; y <= y1; y++) {
                const float *row = img + (size_t)y * (size_t)w;
                for (int x = x0; x <= x1; x++) {
                    double d = (double)row[x] - bg;
                    if (d > 2.0 * rms) {
                        sx += d * x; sy += d * y; sf += d;
                        if (d > pk) pk = d;
                    }
                }
            }
            if (sf <= 0.0) continue;
            double fx = sx / sf, fy = sy / sf;
            // Merge duplicates closer than 1.5 * FWHM
            bool dup = false;
            for (int i = 0; i < count; i++) {
                if (hypot(stars[i].x - fx, stars[i].y - fy) < 1.5 * TS.fwhm_px) {
                    dup = true;
                    break;
                }
            }
            if (dup) continue;
            stars[count].x = fx;
            stars[count].y = fy;
            stars[count].flux = sf;
            stars[count].peak = pk;
            stars[count].fwhm_px = measure_local_fwhm(img, w, h, fx, fy, bg);
            stars[count].snr = (rms > 0.0) ? (pk / rms) : 0.0;
            stars[count].on_slit = is_pixel_on_slit(fx, fy);
            count++;
        }
    }
    free(grid);
#endif
    if (count > 1) {
        qsort(stars, (size_t)count, sizeof(detected_star_t), cmp_star_flux_desc);
    }
    return count;
}

bool tracker_init(void) {
    memset(&TS, 0, sizeof(TS));
    double mean_scale = 0.5 * (G.scale_x + G.scale_y);
    TS.fwhm_px = (mean_scale > 0.0) ? (G.init_fwhm / mean_scale) : 10.0;
    if (TS.fwhm_px < 2.0) TS.fwhm_px = 2.0;
    TS.beta = (G.moffat_beta > 1.0) ? G.moffat_beta : 2.5;
    return true;
}

void tracker_free(void) {
    free(TS.bin_buf);
    free(TS.mask_buf);
    memset(&TS, 0, sizeof(TS));
}

void tracker_reset(void) {
    DBG("Reset tracker");
    TS.acquired = false;
    TS.has_offaxis = false;
    TS.flexure_dx_px = 0.0;
    TS.flexure_dy_px = 0.0;
    TS.last_amp = 0.0;
}

void tracker_set_reference(double ref_x, double ref_y) {
    TS.ref_x = ref_x;
    TS.ref_y = ref_y;
    TS.pred_x = ref_x;
    TS.pred_y = ref_y;
    TS.acquired = true;
    DBG("Tracker set");
}

bool tracker_get_reference(double *ref_x, double *ref_y) {
    if (!TS.acquired) return false;
    if (ref_x) *ref_x = TS.ref_x;
    if (ref_y) *ref_y = TS.ref_y;
    return true;
}

int tracker_acquire_full(
    const float *full_img, int full_w, int full_h,
    detected_star_t *stars_out, int max_stars,
    track_result_t *res
    ) {
    if (!full_img || full_w <= 0 || full_h <= 0) return 0;
    double bg = 0.0, rms = 1.0;
    estimate_bg_rms(full_img, full_w, full_h, &bg, &rms);
    detected_star_t local_stars[TRACKER_MAX_STARS];
    int n = detect_stars_internal(full_img, full_w, full_h, bg, rms, local_stars, TRACKER_MAX_STARS);
    if (stars_out && max_stars > 0 && n > 0) {
        int copy_n = (n < max_stars) ? n : max_stars;
        memcpy(stars_out, local_stars, (size_t)copy_n * sizeof(detected_star_t));
    }
    if (res) {
        memset(res, 0, sizeof(*res));
        res->sky_bg = bg;
        res->sky_rms = rms;
        res->n_stars_detected = n;
    }
    if (n == 0) {
        // In slit mode, the star might already be centered on the slit jaws
        if (G.mode == GUIDE_MODE_SLIT && G.slit_x0 >= 0.0) {
            double sx = G.slit_x0 + G.slit_slope * (0.5 * full_h);
            tracker_set_reference(sx, 0.5 * full_h);
            LOGMSG("No bright peaks found; locking slit center reference at (%.1f, %.1f)", sx, 0.5 * full_h);
        }
        return 0;
    }
    // Update seeing FWHM from brightest off-slit star
    for (int i = 0; i < n; i++) {
        if (!local_stars[i].on_slit && local_stars[i].fwhm_px >= 1.5) {
            TS.fwhm_px = local_stars[i].fwhm_px;
            break;
        }
    }
    // Select primary target and optional off-axis star
    int target_idx = 0;
    int offaxis_idx = -1;
    if (G.mode == GUIDE_MODE_SLIT || G.mode == GUIDE_MODE_SLIT_OFFAXIS) {
        // Prefer star closest to the slit as primary target
        double best_dist = 1e18;
        for (int i = 0; i < n; i++) {
            double sc = G.slit_x0 + G.slit_slope * local_stars[i].y;
            double d = fabs(local_stars[i].x - sc);
            if (d < best_dist) {
                best_dist = d;
                target_idx = i;
            }
        }
        // Look for a bright off-axis star away from slit jaws
        if (G.mode == GUIDE_MODE_SLIT_OFFAXIS) {
            for (int i = 0; i < n; i++) {
                if (i == target_idx) continue;
                double sc = G.slit_x0 + G.slit_slope * local_stars[i].y;
                if (fabs(local_stars[i].x - sc) > (G.slit_width + 2.0 * TS.fwhm_px)) {
                    offaxis_idx = i;
                    break;
                }
            }
        }
    }
    tracker_set_reference(local_stars[target_idx].x, local_stars[target_idx].y);
    TS.last_amp = local_stars[target_idx].peak;
    TS.last_fwhm_t = sl_dtime();
    TS.last_flexure_t = TS.last_fwhm_t;
    if (offaxis_idx >= 0) {
        TS.has_offaxis = true;
        TS.off_ref_x = local_stars[offaxis_idx].x;
        TS.off_ref_y = local_stars[offaxis_idx].y;
        TS.off_pred_x = TS.off_ref_x;
        TS.off_pred_y = TS.off_ref_y;
        LOGMSG("Acquired slit target (%.1f, %.1f) + off-axis star (%.1f, %.1f), FWHM=%.2f px",
               TS.ref_x, TS.ref_y, TS.off_ref_x, TS.off_ref_y, TS.fwhm_px);
    } else {
        TS.has_offaxis = false;
        LOGMSG("Acquired target at (%.1f, %.1f), stars=%d, FWHM=%.2f px",
               TS.ref_x, TS.ref_y, n, TS.fwhm_px);
    }
    if (res) {
        res->valid = true;
        res->x = TS.ref_x;
        res->y = TS.ref_y;
        res->fwhm_arcsec = TS.fwhm_px * 0.5 * (G.scale_x + G.scale_y);
        res->snr = local_stars[target_idx].snr;
    }
    return n;
}

bool tracker_get_next_roi(int full_w, int full_h, int *x0, int *y0, int *w, int *h) {
    if (!TS.acquired || full_w <= 0 || full_h <= 0) return false;
    // In hybrid off-axis + slit mode, we need both regions from the full frame
    if (G.mode == GUIDE_MODE_SLIT_OFFAXIS && TS.has_offaxis) return false;
    int win = G.roi_size;
    int min_win = (int)ceil(6.0 * TS.fwhm_px);
    if (win < min_win) win = min_win;
    if (win >= full_w || win >= full_h) return false;
    int rx0 = (int)floor(TS.pred_x - 0.5 * win);
    int ry0 = (int)floor(TS.pred_y - 0.5 * win);
    if (rx0 < 0) rx0 = 0;
    if (ry0 < 0) ry0 = 0;
    if (rx0 + win > full_w) rx0 = full_w - win;
    if (ry0 + win > full_h) ry0 = full_h - win;
    if (x0) *x0 = rx0;
    if (y0) *y0 = ry0;
    if (w) *w = win;
    if (h) *h = win;
    return true;
}
bool tracker_process_frame(
    const float *buf, int w, int h,
    int roi_x0, int roi_y0, bool is_full_frame,
    track_result_t *res
    ) {
    if (!buf || w <= 0 || h <= 0 || !res){
        DBG("Wrong arguments");
        return false;
    }
    memset(res, 0, sizeof(*res));
    if (!TS.acquired) {
        DBG("Not acquired");
        if (!is_full_frame){
            DBG("Not a full frame");
            return false;
        }
        return tracker_acquire_full(buf, w, h, NULL, 0, res) > 0;
    }
    double bg = 0.0, rms = 1.0;
    estimate_bg_rms(buf, w, h, &bg, &rms);
    res->sky_bg = bg;
    res->sky_rms = rms;
    double now = sl_dtime();
    double mean_scale = 0.5 * (G.scale_x + G.scale_y);
    // Hybrid mode: fast tracking on off-axis star + slow slit-jaw flexure correction
    if (G.mode == GUIDE_MODE_SLIT_OFFAXIS && TS.has_offaxis && is_full_frame) {
        int win = (int)fmax((double)G.roi_size, ceil(6.0 * TS.fwhm_px));
        int ox0 = (int)fmax(0, fmin(w - win, floor(TS.off_pred_x - 0.5 * win)));
        int oy0 = (int)fmax(0, fmin(h - win, floor(TS.off_pred_y - 0.5 * win)));
        int ow = (ox0 + win <= w) ? win : (w - ox0);
        int oh = (oy0 + win <= h) ? win : (h - oy0);
        float *sub_off = malloc((size_t)ow * (size_t)oh * sizeof(float));
        if (!sub_off){
            WARN("malloc()");
            return false;
        }
        for (int y = 0; y < oh; y++) {
            memcpy(sub_off + (size_t)y * ow, buf + (size_t)(oy0 + y) * w + ox0, (size_t)ow * sizeof(float));
        }
        double off_x = 0.0, off_y = 0.0, off_snr = 0.0;
        bool ok_off = fit_roi_moffat(sub_off, ow, oh, ox0, oy0, false, bg, rms,
                                     TS.off_pred_x, TS.off_pred_y, &off_x, &off_y, &off_snr, NULL);
        if (ok_off && (now - TS.last_fwhm_t) >= FWHM_UPDATE_PERIOD) {
            TS.fwhm_px = measure_local_fwhm(sub_off, ow, oh, off_x - ox0, off_y - oy0, bg);
            TS.last_fwhm_t = now;
        }
        free(sub_off);
        if (!ok_off){
            DBG("ROI Moffat not OK");
            return false;
        }
        TS.off_pred_x = off_x;
        TS.off_pred_y = off_y;
        // Periodically check slit jaws to compensate differential flexure/refraction
        if ((now - TS.last_flexure_t) >= SLIT_FLEXURE_PERIOD) {
            int sx0 = (int)fmax(0, fmin(w - win, floor(TS.ref_x - 0.5 * win)));
            int sy0 = (int)fmax(0, fmin(h - win, floor(TS.ref_y - 0.5 * win)));
            int sw = (sx0 + win <= w) ? win : (w - sx0);
            int sh = (sy0 + win <= h) ? win : (h - sy0);
            float *sub_slit = malloc((size_t)sw * (size_t)sh * sizeof(float));
            if (sub_slit) {
                for (int y = 0; y < sh; y++) {
                    memcpy(sub_slit + (size_t)y * sw, buf + (size_t)(sy0 + y) * w + sx0, (size_t)sw * sizeof(float));
                }
                double slit_x = 0.0, slit_y = 0.0, slit_snr = 0.0;
                bool db = false;
                if (fit_roi_moffat(sub_slit, sw, sh, sx0, sy0, true, bg, rms,
                                   TS.ref_x, TS.ref_y, &slit_x, &slit_y, &slit_snr, &db)) {
                    double meas_dx = slit_x - TS.ref_x;
                    double meas_dy = slit_y - TS.ref_y;
                    TS.flexure_dx_px = (1.0 - SLIT_FLEXURE_ALPHA) * TS.flexure_dx_px + SLIT_FLEXURE_ALPHA * meas_dx;
                    TS.flexure_dy_px = (1.0 - SLIT_FLEXURE_ALPHA) * TS.flexure_dy_px + SLIT_FLEXURE_ALPHA * meas_dy;
                }
                free(sub_slit);
            }
            TS.last_flexure_t = now;
        }
        double err_x_px = (off_x - TS.off_ref_x) + TS.flexure_dx_px;
        double err_y_px = (off_y - TS.off_ref_y) + TS.flexure_dy_px;
        res->valid = true;
        res->x = TS.ref_x + err_x_px;
        res->y = TS.ref_y + err_y_px;
        res->dx_arcsec = err_x_px * G.scale_x;
        res->dy_arcsec = err_y_px * G.scale_y;
        res->fwhm_arcsec = TS.fwhm_px * mean_scale;
        res->snr = off_snr;
        return true;
    }
    // Standard single-ROI tracking: GUIDE_MODE_FREE or GUIDE_MODE_SLIT
    bool use_mask = (G.mode == GUIDE_MODE_SLIT || G.mode == GUIDE_MODE_SLIT_OFFAXIS);
    double meas_x = 0.0, meas_y = 0.0, snr = 0.0;
    bool deadband = false;
    bool ok = fit_roi_moffat(buf, w, h, roi_x0, roi_y0, use_mask, bg, rms,
                             TS.pred_x, TS.pred_y, &meas_x, &meas_y, &snr, &deadband);
    res->snr = snr;
    res->fwhm_arcsec = TS.fwhm_px * mean_scale;
    res->in_deadband = deadband;
    if (!ok) {
        DBG("Can't fit Moffat");
        if (deadband) {
            DBG("Star is fully in slit");
            // Star is centered inside the slit; hold position with zero error
            res->x = TS.ref_x;
            res->y = TS.ref_y;
            res->dx_arcsec = 0.0;
            res->dy_arcsec = 0.0;
            TS.pred_x = TS.ref_x;
            TS.pred_y = TS.ref_y;
        }
        return false;
    }
    if (!use_mask && (now - TS.last_fwhm_t) >= FWHM_UPDATE_PERIOD) {
        TS.fwhm_px = measure_local_fwhm(buf, w, h, meas_x - roi_x0, meas_y - roi_y0, bg);
        TS.last_fwhm_t = now;
    }
    TS.pred_x = meas_x;
    TS.pred_y = meas_y;
    res->valid = true;
    res->x = meas_x;
    res->y = meas_y;
    res->dx_arcsec = (meas_x - TS.ref_x) * G.scale_x;
    res->dy_arcsec = (meas_y - TS.ref_y) * G.scale_y;
    return true;
}
