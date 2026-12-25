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
#include <stdint.h>

// Optical guiding modes
typedef enum {
    GUIDE_MODE_FREE = 0,        // Free star (beamsplitter / dichroic)
    GUIDE_MODE_SLIT,            // Star on spectrograph slit jaws
    GUIDE_MODE_SLIT_OFFAXIS,    // Off-axis star + slit feedback
    GUIDE_MODE_AMOUNT
} guide_mode_e;

// Global configuration parameters populated from config file and CLI
typedef struct {
    // Daemon & logging
    char *pidfile;              // PID file path for single-instance lock
    char *logfile;              // Log file path
    int loglevel;               // Logging verbosity (0..5)
    int daemonize;              // Run as background daemon

    // Control socket (for UI / external scripts)
    char *sockpath;             // UNIX socket (@guiderd) or host:port
    int netport;                // Optional TCP port (0 = UNIX socket only)

    // CCD_Capture connection
    int shmkey;                 // Shared memory key (default: 7777777)
    char *ccd_sock;             // UNIX socket path (@ccd_capture) or host:port

    // Optical & plate scale parameters
    double scale_x;             // X pixel scale (arcsec/pix)
    double scale_y;             // Y pixel scale (arcsec/pix)
    int mode;                   // Initial guiding mode (guide_mode_e)
    int roi_size;               // Tracking ROI size in unbinned pixels
    double init_fwhm;           // Initial seeing FWHM estimate (arcsec)
    double moffat_beta;         // Moffat profile beta parameter

    // Slit geometry (in unbinned sensor pixels)
    double slit_x0;             // Slit center X at Y=0
    double slit_slope;          // dX/dY tilt of the slit
    double slit_width;          // Total masked slit width (pixels, including chamfers)
    double min_slit_snr;        // Minimum jaw SNR before entering deadband hold

    // PID & calibration parameters
    double kp;                  // Proportional gain
    double ki;                  // Integral gain
    double kd;                  // Derivative gain
    double max_step_arcsec;     // Maximum single correction step (arcsec)
    double cal_step;            // Calibration probe amplitude (actuator units)
    double offload_interval;    // Minimum interval between telescope offloads (sec)

    // Actuator plugins
    char *corrector_so;         // Local corrector .so plugin (e.g. floating lens)
    char *corrector_args;       // Initialization string for local corrector plugin
    char *telescope_so;         // Telescope drive .so plugin (offload / fallback)
    char *telescope_args;       // Initialization string for telescope plugin

    // Optional config file
    char *conffile;             // Configuration file path

    // Camera acquisition settings sent to ccd_capture on startup
    char *ccd_node;             // Server host/IP or UNIX socket path (NULL = default @ccd_capture)
    char *ccd_port;             // INET command socket port (NULL = UNIX socket)
    double exptime;             // Exposure time in seconds (e.g. 0.05)
    int bitdepth;               // 8 or 16 bit mode (maps to lowres=1 / lowres=0)
    int cam_x0;                 // Hardware ROI X0 (-1 = full frame)
    int cam_y0;                 // Hardware ROI Y0 (-1 = full frame)
    int cam_x1;                 // Hardware ROI X1 (-1 = full frame)
    int cam_y1;                 // Hardware ROI Y1 (-1 = full frame)
} glob_pars;

extern glob_pars G;
