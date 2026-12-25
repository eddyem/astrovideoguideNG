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

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "guider_types.h"

#define TRACKER_MAX_STARS 64

typedef struct {
    double x;           // Full-frame X coordinate (pixels)
    double y;           // Full-frame Y coordinate (pixels)
    double flux;        // Integrated background-subtracted flux (ADU)
    double peak;        // Peak pixel value above background (ADU)
    double fwhm_px;     // Estimated FWHM (pixels)
    double snr;         // Signal-to-noise ratio
    bool on_slit;       // True if object lies inside slit mask
} detected_star_t;

typedef struct {
    bool valid;                 // True if measurement is reliable (not in deadband)
    bool in_deadband;           // True when star fell into slit and jaw SNR < threshold
    double x;                   // Measured target X in full-frame coordinates (pixels)
    double y;                   // Measured target Y in full-frame coordinates (pixels)
    double dx_arcsec;           // Error relative to reference position X (arcsec)
    double dy_arcsec;           // Error relative to reference position Y (arcsec)
    double fwhm_arcsec;         // Current seeing FWHM estimate (arcsec)
    double snr;                 // Current SNR
    double sky_bg;              // Estimated sky background (ADU)
    double sky_rms;             // Estimated background RMS noise (ADU)
    int n_stars_detected;       // Number of stars found on acquisition pass
} track_result_t;

// Initialize internal tracker buffers
bool tracker_init(void);

// Free tracker resources
void tracker_free(void);

// Reset acquisition lock (forces full-frame star search on next frame)
void tracker_reset(void);

// Set explicit reference target coordinates (full-frame pixels)
void tracker_set_reference(double ref_x, double ref_y);

// Get current reference coordinates
bool tracker_get_reference(double *ref_x, double *ref_y);

// First-pass full-frame acquisition: estimates background/RMS, detects stars,
// selects target (and off-axis guide star if available), and sets initial reference.
int tracker_acquire_full(
    const float *full_img, int full_w, int full_h,
    detected_star_t *stars_out, int max_stars,
    track_result_t *res
    );

// Query desired ROI window in full-frame coordinates for the next frame.
// Returns false if a full frame is required (e.g., before acquisition or in SLIT_OFFAXIS mode).
bool tracker_get_next_roi(int full_w, int full_h, int *x0, int *y0, int *w, int *h);

// Process either a cropped ROI (is_full_frame == false, origin at roi_x0, roi_y0)
// or a full frame (is_full_frame == true) and compute guiding errors (dx_arcsec, dy_arcsec).
bool tracker_process_frame(
    const float *buf, int w, int h,
    int roi_x0, int roi_y0, bool is_full_frame,
    track_result_t *res
    );
