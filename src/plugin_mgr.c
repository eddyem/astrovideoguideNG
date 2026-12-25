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

#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <usefull_macros.h>

#include "guider_types.h"
#include "plugin_mgr.h"

#define HEADROOM_OFFLOAD_THRESH 0.15    // Trigger offload when <15% travel remains
#define OFFLOAD_SETTLE_TIMEOUT  15.0    // Max wait time for telescope move (sec)

typedef struct {
    void *dl_handle;
    guide_actuator_t *ops;
    calib_matrix_t cal;
} loaded_plugin_t;

static struct {
    loaded_plugin_t corr;           // Local fast corrector (floating lens / tip-tilt)
    loaded_plugin_t tel;            // Telescope drive plugin (slow offload / fallback)

    // Accumulated local corrector deflection from center (in arcsec)
    double corr_accum_dx;
    double corr_accum_dy;

    // Offload timing & state tracking
    double last_offload_time;
    bool offload_in_progress;
    double offload_start_time;
} PM = {
    .corr = { .cal = { 1.0, 0.0, 0.0, 1.0, true } },
    .tel  = { .cal = { 1.0, 0.0, 0.0, 1.0, true } },
    .corr_accum_dx = 0.0,
    .corr_accum_dy = 0.0,
    .last_offload_time = 0.0,
    .offload_in_progress = false,
    .offload_start_time = 0.0
};

static bool load_single_plugin(const char *so_path, const char *args, const char *role, loaded_plugin_t *out) {
    if (!so_path || !*so_path) return false;

    dlerror();
    void *handle = dlopen(so_path, RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        LOGERR("Failed to load %s plugin '%s': %s", role, so_path, dlerror());
        WARNX("Failed to load %s plugin '%s': %s", role, so_path, dlerror());
        return false;
    }

    guide_actuator_t *ops = (guide_actuator_t *)dlsym(handle, GUIDER_PLUGIN_SYMBOL);
    const char *err = dlerror();
    if (err || !ops) {
        WARNX("Bad plugin %s", so_path);
        LOGERR("Symbol '%s' not found in %s plugin '%s': %s",
               GUIDER_PLUGIN_SYMBOL, role, so_path, err ? err : "NULL");
        dlclose(handle);
        return false;
    }

    if (ops->api_version != GUIDER_PLUGIN_API_VERSION) {
        WARNX("Bad plugin's API version %s / %d", so_path, ops->api_version);
        LOGERR("API version mismatch in %s plugin '%s': expected %d, got %d",
               role, so_path, GUIDER_PLUGIN_API_VERSION, ops->api_version);
        dlclose(handle);
        return false;
    }

    if (!ops->init || !ops->close || !ops->get_state || !ops->move_rel) {
        DBG("Plugin %s is unusable", so_path);
        LOGERR("Plugin '%s' (%s) misses mandatory callbacks", so_path, role);
        dlclose(handle);
        return false;
    }

    if (ops->init(args ? args : "") != 0) {
        WARNX("Failed to init plugin %s", so_path);
        LOGERR("Initialization failed for %s plugin '%s' (args='%s')",
               role, ops->name ? ops->name : so_path, args ? args : "");
        dlclose(handle);
        return false;
    }

    out->dl_handle = handle;
    out->ops = ops;
    DBG("Plugin %s loaded", so_path);
    LOGMSG("Loaded %s plugin '%s' from %s", role, ops->name ? ops->name : "unnamed", so_path);
    return true;
}

static void unload_single_plugin(loaded_plugin_t *p, const char *role) {
    if (!p->dl_handle) return;
    if (p->ops && p->ops->close) {
        p->ops->close();
    }
    dlclose(p->dl_handle);
    p->dl_handle = NULL;
    p->ops = NULL;
    LOGMSG("Unloaded %s plugin", role);
}

bool plugin_mgr_init(void) {
    bool ok = true;
    if (G.corrector_so) {
        if (!load_single_plugin(G.corrector_so, G.corrector_args, "corrector", &PM.corr)) {
            ok = false;
        }
    }
    if (G.telescope_so) {
        if (!load_single_plugin(G.telescope_so, G.telescope_args, "telescope", &PM.tel)) {
            ok = false;
        }
    }
    PM.corr_accum_dx = 0.0;
    PM.corr_accum_dy = 0.0;
    PM.last_offload_time = 0.0;
    PM.offload_in_progress = false;
    return ok;
}

void plugin_mgr_close(void) {
    unload_single_plugin(&PM.corr, "corrector");
    unload_single_plugin(&PM.tel, "telescope");
}

bool plugin_mgr_has_corrector(void) {
    return PM.corr.ops != NULL;
}

bool plugin_mgr_has_telescope(void) {
    return PM.tel.ops != NULL;
}

actuator_state_t plugin_mgr_corr_state(void) {
    if (!PM.corr.ops) return ACT_DISCONNECTED;
    return PM.corr.ops->get_state();
}

actuator_state_t plugin_mgr_tel_state(void) {
    if (!PM.tel.ops) return ACT_DISCONNECTED;
    return PM.tel.ops->get_state();
}

bool plugin_mgr_corr_headroom(double *u_rem, double *v_rem) {
    if (!PM.corr.ops || !PM.corr.ops->get_headroom) return false;
    return PM.corr.ops->get_headroom(u_rem, v_rem);
}

bool plugin_mgr_is_offloading(void) {
    return PM.offload_in_progress;
}

void plugin_mgr_set_corr_matrix(const calib_matrix_t *mat) {
    if (mat) PM.corr.cal = *mat;
}

void plugin_mgr_set_tel_matrix(const calib_matrix_t *mat) {
    if (mat) PM.tel.cal = *mat;
}

calib_matrix_t plugin_mgr_get_corr_matrix(void) {
    return PM.corr.cal;
}

calib_matrix_t plugin_mgr_get_tel_matrix(void) {
    return PM.tel.cal;
}

static inline void arcsec_to_actuator(const calib_matrix_t *m, double dx, double dy, double *du, double *dv) {
    *du = m->m00 * dx + m->m01 * dy;
    *dv = m->m10 * dx + m->m11 * dy;
}

bool plugin_mgr_move_corr_raw(double du, double dv) {
    if (!PM.corr.ops) return false;
    return PM.corr.ops->move_rel(du, dv);
}

bool plugin_mgr_move_tel_raw(double du, double dv) {
    if (!PM.tel.ops) return false;
    return PM.tel.ops->move_rel(du, dv);
}

bool plugin_mgr_center_corrector(void) {
    if (!PM.corr.ops) return false;
    PM.corr_accum_dx = 0.0;
    PM.corr_accum_dy = 0.0;
    if (PM.corr.ops->center) {
        return PM.corr.ops->center();
    }
    return false;
}

// Check if local corrector is near or at its mechanical limit
static bool corrector_needs_offload(actuator_state_t st) {
    if (st == ACT_LIMIT_REACHED) return true;
    double u_rem = 1.0, v_rem = 1.0;
    if (plugin_mgr_corr_headroom(&u_rem, &v_rem)) {
        if (u_rem < HEADROOM_OFFLOAD_THRESH || v_rem < HEADROOM_OFFLOAD_THRESH) {
            return true;
        }
    }
    return false;
}

bool plugin_mgr_apply(double dx_arcsec, double dy_arcsec, const guide_telemetry_t *tel) {
    double now = sl_dtime();
    bool has_corr = plugin_mgr_has_corrector();
    bool has_tel  = plugin_mgr_has_telescope();

    actuator_state_t corr_st = plugin_mgr_corr_state();
    actuator_state_t tel_st  = plugin_mgr_tel_state();

    // Update offload completion state
    if (PM.offload_in_progress) {
        if (tel_st == ACT_READY) {
            PM.offload_in_progress = false;
            LOGMSG("Telescope offload slew finished; local corrector settled near center");
        } else if ((now - PM.offload_start_time) > OFFLOAD_SETTLE_TIMEOUT) {
            PM.offload_in_progress = false;
            LOGWARN("Telescope offload timed out after %.1f s", OFFLOAD_SETTLE_TIMEOUT);
        } else if (tel_st == ACT_ERROR || tel_st == ACT_DISCONNECTED) {
            PM.offload_in_progress = false;
            LOGERR("Telescope plugin reported error during offload");
        }
    }

    // Forward telemetry to plugins if hooks are implemented
    if (tel) {
        guide_telemetry_t t_copy = *tel;
        t_copy.offload_active = PM.offload_in_progress;
        if (PM.corr.ops && PM.corr.ops->update_telemetry) PM.corr.ops->update_telemetry(&t_copy);
        if (PM.tel.ops && PM.tel.ops->update_telemetry)   PM.tel.ops->update_telemetry(&t_copy);
    }

    // Dry-run mode (no plugins loaded)
    if (!has_corr && !has_tel) return true;

    // Case 1: Only telescope drive plugin is configured (no local corrector)
    if (!has_corr && has_tel) {
        if (tel_st != ACT_READY) return false;
        if ((now - PM.last_offload_time) < G.offload_interval) {
            return true; // Rate-limited: wait until offload_interval elapses
        }
        double du, dv;
        arcsec_to_actuator(&PM.tel.cal, dx_arcsec, dy_arcsec, &du, &dv);
        if (PM.tel.ops->move_rel(du, dv)) {
            PM.last_offload_time = now;
            PM.offload_in_progress = true;
            PM.offload_start_time = now;
            LOGDBG("Telescope direct correction: dx=%.3f\" dy=%.3f\" -> du=%.3f dv=%.3f",
                   dx_arcsec, dy_arcsec, du, dv);
            return true;
        }
        return false;
    }

    // Case 2: Local corrector is present (with or without telescope offload plugin)
    bool moved_corr = false;
    if (corr_st == ACT_READY || corr_st == ACT_LIMIT_REACHED) {
        double du, dv;
        arcsec_to_actuator(&PM.corr.cal, dx_arcsec, dy_arcsec, &du, &dv);

        // Even during telescope offload (PM.offload_in_progress == true),
        // the local corrector keeps tracking and compensating star jitter/motion!
        if (PM.corr.ops->move_rel(du, dv)) {
            PM.corr_accum_dx += dx_arcsec;
            PM.corr_accum_dy += dy_arcsec;
            moved_corr = true;
            corr_st = plugin_mgr_corr_state();
        }
    } else if (corr_st == ACT_MOVING) {
        LOGDBG("Local corrector busy, skipping frame correction");
    } else {
        LOGWARN("Local corrector unavailable (state=%d)", corr_st);
    }

    // Check if we should offload accumulated deflection to the telescope drives
    if (has_tel && !PM.offload_in_progress && tel_st == ACT_READY) {
        bool need_offload = corrector_needs_offload(corr_st);
        bool interval_ok  = (now - PM.last_offload_time) >= G.offload_interval;

        if (need_offload && interval_ok) {
            // Command telescope to absorb the accumulated corrector offset.
            // Do NOT blindly center() the corrector: as the telescope slews,
            // closed-loop tracking will naturally drive the corrector back toward zero.
            double off_dx = PM.corr_accum_dx;
            double off_dy = PM.corr_accum_dy;

            // Include residual error if corrector already hit hard stop
            if (!moved_corr && corr_st == ACT_LIMIT_REACHED) {
                off_dx += dx_arcsec;
                off_dy += dy_arcsec;
            }

            double t_du, t_dv;
            arcsec_to_actuator(&PM.tel.cal, off_dx, off_dy, &t_du, &t_dv);

            if (PM.tel.ops->move_rel(t_du, t_dv)) {
                PM.last_offload_time = now;
                PM.offload_in_progress = true;
                PM.offload_start_time = now;
                // Reset accumulated offset counter (telescope is now removing it)
                PM.corr_accum_dx = 0.0;
                PM.corr_accum_dy = 0.0;
                LOGMSG("Triggered telescope offload: dX=%.2f dY=%.2f (t_du=%.3f, t_dv=%.3f)",
                       off_dx, off_dy, t_du, t_dv);
            } else {
                LOGWARN("Telescope offload command rejected by plugin");
            }
        }
    }
    return moved_corr;
}

int plugin_mgr_custom_cmd(const char *target, const char *cmd, char *ans, size_t anslen) {
    loaded_plugin_t *p = NULL;
    if (target && strcmp(target, "corr") == 0) p = &PM.corr;
    else if (target && strcmp(target, "tel") == 0) p = &PM.tel;
    if (!p || !p->ops) {
        if (ans && anslen) snprintf(ans, anslen, "ERR: plugin '%s' not loaded", target ? target : "");
        return -1;
    }
    if (!p->ops->custom_cmd) {
        if (ans && anslen) snprintf(ans, anslen, "ERR: custom_cmd not supported");
        return -1;
    }
    return p->ops->custom_cmd(cmd, ans, anslen);
}
