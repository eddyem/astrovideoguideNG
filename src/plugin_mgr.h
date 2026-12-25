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
#include "guider_plugin.h"

// 2x2 transformation matrix: [du; dv] = M * [dx_arcsec; dy_arcsec]
typedef struct {
    double m00, m01;
    double m10, m11;
    bool valid;
} calib_matrix_t;

// Initialize and load configured .so plugins (corrector and/or telescope)
bool plugin_mgr_init(void);

// Unload plugins and release resources
void plugin_mgr_close(void);

// Check availability of loaded plugins
bool plugin_mgr_has_corrector(void);
bool plugin_mgr_has_telescope(void);

// Get current states and remaining headroom [0.0 .. 1.0]
actuator_state_t plugin_mgr_corr_state(void);
actuator_state_t plugin_mgr_tel_state(void);
bool plugin_mgr_corr_headroom(double *u_rem, double *v_rem);
bool plugin_mgr_is_offloading(void);

// Set or query 2x2 calibration matrices
void plugin_mgr_set_corr_matrix(const calib_matrix_t *mat);
void plugin_mgr_set_tel_matrix(const calib_matrix_t *mat);
calib_matrix_t plugin_mgr_get_corr_matrix(void);
calib_matrix_t plugin_mgr_get_tel_matrix(void);

// Direct raw movement in actuator units (used during calibration)
bool plugin_mgr_move_corr_raw(double du, double dv);
bool plugin_mgr_move_tel_raw(double du, double dv);

// Center local corrector and reset accumulated offset tracker
bool plugin_mgr_center_corrector(void);

// Main closed-loop step:
// Applies PID correction (dx_arcsec, dy_arcsec) via local corrector and/or
// triggers rate-limited telescope offload while local corrector catches the star.
bool plugin_mgr_apply(double dx_arcsec, double dy_arcsec, const guide_telemetry_t *tel);

// Forward custom command to "corr" or "tel" plugin
int plugin_mgr_custom_cmd(const char *target, const char *cmd, char *ans, size_t anslen);
