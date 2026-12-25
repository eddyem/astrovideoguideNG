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

#define GUIDER_PLUGIN_API_VERSION 1
#define GUIDER_PLUGIN_SYMBOL      "guider_actuator_entry"

// Actuator operational state
typedef enum {
    ACT_DISCONNECTED = 0,
    ACT_READY,          // Idle and ready for commands
    ACT_MOVING,         // Executing a move command
    ACT_LIMIT_REACHED,  // Reached travel limit (needs telescope offload)
    ACT_ERROR           // Hardware or communication fault
} actuator_state_t;

// Telemetry snapshot passed to plugins on each frame
typedef struct {
    double dx_arcsec;   // Measured X error (arcsec)
    double dy_arcsec;   // Measured Y error (arcsec)
    double fwhm_arcsec; // Current seeing FWHM (arcsec)
    double snr;         // Target SNR
    bool on_slit;       // True if guiding on spectrograph slit jaws
    bool offload_active;// True while telescope offload move is in progress
} guide_telemetry_t;

// Standard C ABI exported by every actuator .so plugin
typedef struct {
    int api_version;
    const char *name;

    // Lifecycle
    int (*init)(const char *args);
    void (*close)(void);

    // Non-blocking status query
    actuator_state_t (*get_state)(void);

    // Relative move in actuator-native calibrated axes (du, dv)
    bool (*move_rel)(double du, double dv);

    // Return to neutral/home position (used for local floating lens)
    bool (*center)(void);

    // Query remaining normalized travel headroom [0.0 .. 1.0] per axis
    // Returns false if not applicable (e.g. unlimited telescope drives)
    bool (*get_headroom)(double *u_rem, double *v_rem);

    // Optional telemetry update hook
    void (*update_telemetry)(const guide_telemetry_t *tel);

    // Custom text command handler (compatible with socket pass-through)
    int (*custom_cmd)(const char *cmd, char *ans, size_t anslen);
} guide_actuator_t;
