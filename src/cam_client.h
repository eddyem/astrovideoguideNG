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
#include <usefull_macros.h>

// Metadata of the grabbed frame
typedef struct {
    uint64_t imnumber;      // Sequential frame counter from ccd_capture
    double timestamp;       // Frame acquisition timestamp (UNIX seconds)
    int full_w;             // Full frame width in SHM (pixels)
    int full_h;             // Full frame height in SHM (pixels)
    int bitpix;             // 8 or 16
    double exptime;         // Actual exposure time (seconds)
    double pix_x_um;        // Physical pixel size X (microns)
    double pix_y_um;        // Physical pixel size Y (microns)
} frame_meta_t;

bool shm_client_init(void);
// Send "infty=0" to stop acquisition loop, close socket and detach SHM
void shm_client_close(void);

// Send a raw text command
bool shm_send_raw_cmd(const char *cmd, sl_ringbuffer_t *ans);

// Update camera parameters on the fly using library helpers
bool shm_set_exptime(float exptime_sec);
float shm_get_exptime();
bool shm_set_bitdepth(int bits);
bool shm_set_hw_roi(int x0, int y0, int x1, int y1);
bool shm_set_infty(int enable);

// Wait for a new frame (imnumber > last_imnumber) up to timeout_ms.
// Extracts requested window [req_x0..req_x0+req_w) (or full frame if req_w <= 0 || req_h <= 0)
// into *dst_buf (reallocated as needed).
bool shm_grab_roi_float(
    size_t *last_imnumber,
    int timeout_ms,
    int req_x0, int req_y0, int req_w, int req_h,
    float **dst_buf, size_t *dst_cap,
    int *out_x0, int *out_y0, int *out_w, int *out_h,
    frame_meta_t *meta
    );

// Convenience wrapper: grab full frame into float buffer
bool shm_grab_full_float(
    size_t *last_imnumber,
    int timeout_ms,
    float **dst_buf, size_t *dst_cap,
    frame_meta_t *meta
    );
