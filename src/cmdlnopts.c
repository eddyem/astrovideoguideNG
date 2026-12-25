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

#include <stdlib.h>
#include <string.h>
#include <usefull_macros.h>

#include "cmdlnopts.h"

// Default global configuration values
glob_pars G = {
    .pidfile          = "/tmp/guiderd.pid",
    .logfile          = NULL,
    .loglevel         = LOGLEVEL_MSG,
    .daemonize        = 0,

    .sockpath         = "@guiderd",
    .netport          = 0,

    .shmkey           = 7777777,
    .ccd_sock         = "@ccd_capture",

    .scale_x          = 0.10,
    .scale_y          = 0.10,
    .mode             = GUIDE_MODE_FREE,
    .roi_size         = 128,
    .init_fwhm        = 1.5,
    .moffat_beta      = 2.5,

    .slit_x0          = -1.0,
    .slit_slope       = 0.0,
    .slit_width       = 12.0,
    .min_slit_snr     = 5.0,

    .kp               = 0.6,
    .ki               = 0.1,
    .kd               = 0.0,
    .max_step_arcsec  = 5.0,
    .cal_step         = 100.0,
    .offload_interval = 10.0,

    .corrector_so     = NULL,
    .corrector_args   = NULL,
    .telescope_so     = NULL,
    .telescope_args   = NULL,

    .conffile         = NULL,

    .exptime          = 0.05,
    .bitdepth         = 8,
    .cam_x0           = -1,
    .cam_x1           = -1,
    .cam_y0           = -1,
    .cam_y1           = -1,
};

static sl_option_t cmdlnopts[] = {
    // General & daemon options
    {"conffile",         NEED_ARG, NULL, 'c', arg_string, APTR(&G.conffile),         "configuration file path"},
    {"daemon",           NO_ARGS,  NULL, 'd', arg_none,   APTR(&G.daemonize),        "run as background daemon"},
    {"logfile",          NEED_ARG, NULL, 'l', arg_string, APTR(&G.logfile),          "log file path"},
    {"loglevel",         NEED_ARG, NULL, 'v', arg_int,    APTR(&G.loglevel),         "log verbosity level (0..5)"},
    {"pidfile",          NEED_ARG, NULL, 'P', arg_string, APTR(&G.pidfile),          "PID file path"},

    // IPC & sockets
    {"ccd-sock",         NEED_ARG, NULL, 'S', arg_string, APTR(&G.ccd_sock),         "ccd_capture socket (@ccd_capture or host:port)"},
    {"port",             NEED_ARG, NULL, 'p', arg_int,    APTR(&G.netport),          "optional TCP control port (0 = UNIX socket only)"},
    {"shmkey",           NEED_ARG, NULL, 'k', arg_int,    APTR(&G.shmkey),           "ccd_capture shared memory key"},
    {"sockpath",         NEED_ARG, NULL, 's', arg_string, APTR(&G.sockpath),         "guider control UNIX socket name"},

    // Optical & detector settings
    {"fwhm",             NEED_ARG, NULL, 'f', arg_double, APTR(&G.init_fwhm),        "initial seeing FWHM estimate (arcsec)"},
    {"mode",             NEED_ARG, NULL, 'm', arg_int,    APTR(&G.mode),             "guiding mode: 0=free, 1=slit, 2=slit+offaxis"},
    {"moffat-beta",      NEED_ARG, NULL,  0,  arg_double, APTR(&G.moffat_beta),      "Moffat profile beta parameter"},
    {"roi",              NEED_ARG, NULL, 'r', arg_int,    APTR(&G.roi_size),         "tracking ROI size in unbinned pixels"},
    {"scale-x",          NEED_ARG, NULL, 'X', arg_double, APTR(&G.scale_x),          "X pixel scale (arcsec/pix)"},
    {"scale-y",          NEED_ARG, NULL, 'Y', arg_double, APTR(&G.scale_y),          "Y pixel scale (arcsec/pix)"},

    // Slit geometry
    {"min-slit-snr",     NEED_ARG, NULL,  0,  arg_double, APTR(&G.min_slit_snr),     "minimum slit jaw SNR before deadband hold"},
    {"slit-slope",       NEED_ARG, NULL,  0,  arg_double, APTR(&G.slit_slope),       "slit tilt dX/dY"},
    {"slit-width",       NEED_ARG, NULL,  0,  arg_double, APTR(&G.slit_width),       "total masked slit width in pixels"},
    {"slit-x0",          NEED_ARG, NULL,  0,  arg_double, APTR(&G.slit_x0),          "slit center X coordinate at Y=0"},

    // Control loop & calibration
    {"cal-step",         NEED_ARG, NULL,  0,  arg_double, APTR(&G.cal_step),         "calibration probe step size"},
    {"kd",               NEED_ARG, NULL,  0,  arg_double, APTR(&G.kd),               "PID derivative gain"},
    {"ki",               NEED_ARG, NULL,  0,  arg_double, APTR(&G.ki),               "PID integral gain"},
    {"kp",               NEED_ARG, NULL,  0,  arg_double, APTR(&G.kp),               "PID proportional gain"},
    {"max-step",         NEED_ARG, NULL,  0,  arg_double, APTR(&G.max_step_arcsec),  "maximum single correction step (arcsec)"},
    {"offload-interval", NEED_ARG, NULL,  0,  arg_double, APTR(&G.offload_interval), "minimum interval between telescope offloads (s)"},

    // Actuator plugins
    {"corrector-args",   NEED_ARG, NULL, 'A', arg_string, APTR(&G.corrector_args),   "local corrector plugin initialization arguments"},
    {"corrector-plugin", NEED_ARG, NULL, 'C', arg_string, APTR(&G.corrector_so),     "local corrector .so plugin path"},
    {"telescope-args",   NEED_ARG, NULL, 'a', arg_string, APTR(&G.telescope_args),   "telescope drive plugin initialization arguments"},
    {"telescope-plugin", NEED_ARG, NULL, 'T', arg_string, APTR(&G.telescope_so),     "telescope drive .so plugin path"},

    // CCD parameters
    {"bitdepth",         NEED_ARG, NULL, 'b', arg_int,    APTR(&G.bitdepth),         "camera bit depth: 8 or 16"},
    {"cam-x0",           NEED_ARG, NULL,  0,  arg_int,    APTR(&G.cam_x0),           "hardware ROI X0 (-1 for full frame)"},
    {"cam-y0",           NEED_ARG, NULL,  0,  arg_int,    APTR(&G.cam_y0),           "hardware ROI Y0 (-1 for full frame)"},
    {"cam-x1",           NEED_ARG, NULL,  0,  arg_int,    APTR(&G.cam_x1),           "hardware ROI X1 (-1 for full frame)"},
    {"cam-y1",           NEED_ARG, NULL,  0,  arg_int,    APTR(&G.cam_y1),           "hardware ROI Y1 (-1 for full frame)"},
    {"exptime",          NEED_ARG, NULL, 'x', arg_double, APTR(&G.exptime),          "camera exposure time (seconds)"},
    {"ccd-node",         NEED_ARG, NULL,  0,  arg_string, APTR(&G.ccd_node),         "ccd_capture host/IP or UNIX socket name (default: @ccd_capture)"},
    {"ccd-port",         NEED_ARG, NULL,  0,  arg_string, APTR(&G.ccd_port),         "ccd_capture INET command socket port"},

    end_option
};

void parse_args(int *argc, char ***argv) {
    sl_helpstring("Usage: guiderd [args]\n\nModular autoguider daemon for slit and off-axis guiding.\n");

    // Pre-scan CLI arguments to extract --conffile (-c) before applying CLI overrides
    int saved_argc = *argc;
    char **saved_argv = *argv;
    for (int i = 1; i < saved_argc; i++) {
        if ((strcmp(saved_argv[i], "-c") == 0 || strcmp(saved_argv[i], "--conffile") == 0) && i + 1 < saved_argc) {
            G.conffile = strdup(saved_argv[i + 1]);
            break;
        } else if (strncmp(saved_argv[i], "--conffile=", 11) == 0) {
            G.conffile = strdup(saved_argv[i] + 11);
            break;
        }
    }

    // Load configuration file first so CLI flags take precedence
    if (G.conffile) {
        int nopts = sl_conf_readopts(G.conffile, cmdlnopts);
        if (nopts < 0) {
            ERRX("Failed to read configuration file: %s", G.conffile);
        }
    }

    // Parse command line arguments (overriding config file values)
    sl_parseargs(argc, argv, cmdlnopts);

    // Basic sanity checks
    if (!G.corrector_so && !G.telescope_so) {
        WARNX("Neither --corrector-plugin nor --telescope-plugin specified; running in dry-run mode");
    }
    if (G.scale_x <= 0.0 || G.scale_y <= 0.0) {
        ERRX("Invalid pixel scale: scale_x=%.4f, scale_y=%.4f", G.scale_x, G.scale_y);
    }
    if (G.roi_size < 16) {
        ERRX("ROI size must be at least 16 pixels (got %d)", G.roi_size);
    }
    if (G.offload_interval < 1.0) {
        G.offload_interval = 1.0;
    }
}
