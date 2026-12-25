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
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <usefull_macros.h>

#include "cmdlnopts.h"
#include "guider_types.h"
#include "plugin_mgr.h"
#include "cam_client.h"
#include "tracker.h"

typedef enum {
    CAL_NONE = 0,
    CAL_CORRECTOR,
    CAL_TELESCOPE
} cal_target_e;

static volatile sig_atomic_t running = 1;
static pthread_mutex_t state_mtx = PTHREAD_MUTEX_INITIALIZER;

static sl_sock_int_t guiding_enabled = {.val = 0}, mode;
static sl_sock_double_t dkp, dki, dkd;

static struct {
    bool guiding_enabled;
    uint8_t mode;
    double kp;
    double ki;
    double kd;
    double int_x;
    double int_y;
    double prev_dx;
    double prev_dy;
    double prev_time;

    bool reacquire_req;
    cal_target_e cal_req;
    track_result_t last_res;
    frame_meta_t last_meta;
} GS = {0};

static void sig_handler(int sig) {
    (void)sig;
    running = 0;
}

static inline double clamp_val(double v, double lim) {
    if (v > lim) return lim;
    if (v < -lim) return -lim;
    return v;
}

// Compute 2x2 calibration matrix mapping (dx", dy") -> (du, dv) from axis step responses
static bool compute_inv_matrix(
    double step_u, double dx_u, double dy_u,
    double step_v, double dx_v, double dy_v,
    calib_matrix_t *out
) {
    // Forward response: [dx; dy] = [dx_u/du  dx_v/dv; dy_u/du  dy_v/dv] * [du; dv]
    double a00 = dx_u / step_u, a01 = dx_v / step_v;
    double a10 = dy_u / step_u, a11 = dy_v / step_v;
    double det = a00 * a11 - a01 * a10;
    if (fabs(det) < 1e-9) return false;

    // Negate so positive error produces corrective opposite motion
    out->m00 = -a11 / det;
    out->m01 =  a01 / det;
    out->m10 =  a10 / det;
    out->m11 = -a00 / det;
    out->valid = true;
    return true;
}

// Socket command handlers
static sl_sock_hresult_e h_guide(sl_sock_t *s, sl_sock_hitem_t *item, const char *val) {
    pthread_mutex_lock(&state_mtx);
    sl_sock_hresult_e r = sl_sock_inthandler(s, item, val);
    if (val && r == RESULT_OK) {
        GS.int_x = GS.int_y = 0.0;
        GS.prev_time = 0.0;
        GS.guiding_enabled = guiding_enabled.val ? true : false;
    }
    pthread_mutex_unlock(&state_mtx);
    return r;
}

// common handler for PID coefficients setter/getter
static sl_sock_hresult_e h_PID(sl_sock_t *s, sl_sock_hitem_t *item, const char *val) {
    pthread_mutex_lock(&state_mtx);
    sl_sock_hresult_e r = sl_sock_dblhandler(s, item, val);
    if (val && r == RESULT_OK) { // setter
        GS.kd = dkd.val;
        GS.kp = dkp.val;
        GS.ki = dki.val;
    }
    pthread_mutex_unlock(&state_mtx);
    return r;
}

static sl_sock_hresult_e h_mode(sl_sock_t *s, sl_sock_hitem_t *item, const char *val) {
    pthread_mutex_lock(&state_mtx);
    sl_sock_hresult_e r = sl_sock_inthandler(s, item, val);
    if (val && r == RESULT_OK) {
        uint8_t modeval = mode.val;
        if(modeval >= GUIDE_MODE_AMOUNT) return RESULT_BADVAL;
        GS.mode = modeval;
        GS.reacquire_req = true;
    }
    pthread_mutex_unlock(&state_mtx);
    return r;
}

static sl_sock_hresult_e h_reacquire(sl_sock_t *s, sl_sock_hitem_t *item, const char *val) {
    (void)s; (void)item; (void)val;
    pthread_mutex_lock(&state_mtx);
    GS.reacquire_req = true;
    GS.int_x = GS.int_y = 0.0;
    pthread_mutex_unlock(&state_mtx);
    return RESULT_OK;
}

static sl_sock_hresult_e h_center(sl_sock_t *s, sl_sock_hitem_t *item, const char *val) {
    (void)s; (void)item; (void)val;
    pthread_mutex_lock(&state_mtx);
    bool ok = plugin_mgr_center_corrector();
    GS.int_x = GS.int_y = 0.0;
    pthread_mutex_unlock(&state_mtx);
    return ok ? RESULT_OK : RESULT_FAIL;
}

static sl_sock_hresult_e h_ref(sl_sock_t *s, sl_sock_hitem_t *item, const char *val) {
    (void)item;
    double rx = 0.0, ry = 0.0;
    if (!val) {
        pthread_mutex_lock(&state_mtx);
        bool ok = tracker_get_reference(&rx, &ry);
        pthread_mutex_unlock(&state_mtx);
        if (!ok) return RESULT_FAIL;
        char buf[64];
        snprintf(buf, sizeof(buf), "ref=%.2f,%.2f\n", rx, ry);
        sl_sock_sendstrmessage(s, buf);
        return RESULT_SILENCE;
    }
    if (sscanf(val, "%lf,%lf", &rx, &ry) != 2) return RESULT_BADVAL;
    pthread_mutex_lock(&state_mtx);
    tracker_set_reference(rx, ry);
    GS.int_x = GS.int_y = 0.0;
    pthread_mutex_unlock(&state_mtx);
    return RESULT_OK;
}

static sl_sock_hresult_e h_exptime(sl_sock_t *s, sl_sock_hitem_t *item, const char *val) {
    if (!val){
        char buf[64];
        snprintf(buf, sizeof(buf), "%s=%g\n", item->key, shm_get_exptime());
        sl_sock_sendstrmessage(s, buf);
        return RESULT_SILENCE;
    }
    double exp_s = 0.0;
    if (!sl_str2d(&exp_s, val) || exp_s <= 0.0) return RESULT_BADVAL;
    pthread_mutex_lock(&state_mtx);
    bool ok = shm_set_exptime((float)exp_s);
    if (ok) G.exptime = exp_s;
    pthread_mutex_unlock(&state_mtx);
    return ok ? RESULT_OK : RESULT_FAIL;
}

static sl_sock_hresult_e h_calcorr(sl_sock_t *s, sl_sock_hitem_t *item, const char *val) {
    (void)s; (void)item; (void)val;
    if (!plugin_mgr_has_corrector()) return RESULT_FAIL;
    pthread_mutex_lock(&state_mtx);
    GS.cal_req = CAL_CORRECTOR;
    pthread_mutex_unlock(&state_mtx);
    return RESULT_OK;
}

static sl_sock_hresult_e h_caltel(sl_sock_t *s, sl_sock_hitem_t *item, const char *val) {
    (void)s; (void)item; (void)val;
    if (!plugin_mgr_has_telescope()) return RESULT_FAIL;
    pthread_mutex_lock(&state_mtx);
    GS.cal_req = CAL_TELESCOPE;
    pthread_mutex_unlock(&state_mtx);
    return RESULT_OK;
}

static sl_sock_hresult_e h_plugin_cmd(sl_sock_t *s, sl_sock_hitem_t *item, const char *val) {
    if (!val || !*val) return RESULT_BADVAL;
    char ans[256] = {0};
    pthread_mutex_lock(&state_mtx);
    int rc = plugin_mgr_custom_cmd(item->key, val, ans, sizeof(ans));
    pthread_mutex_unlock(&state_mtx);
    char out[300];
    snprintf(out, sizeof(out), "%s\n", ans[0] ? ans : (rc == 0 ? "OK" : "FAIL"));
    sl_sock_sendstrmessage(s, out);
    return RESULT_SILENCE;
}

static sl_sock_hresult_e h_status(sl_sock_t *s, sl_sock_hitem_t *item, const char *val) {
    (void)item; (void)val;
    double u_rem = -1.0, v_rem = -1.0;
    pthread_mutex_lock(&state_mtx);
    plugin_mgr_corr_headroom(&u_rem, &v_rem);
    char buf[512];
    snprintf(buf, sizeof(buf),
        "guide=%lld mode=%d valid=%d deadband=%d frame=%zu x=%.2f y=%.2f "
        "dx=%.3f dy=%.3f fwhm=%.2f snr=%.1f headroom=%.2f,%.2f offload=%d\n",
        (long long)GS.guiding_enabled, GS.mode, GS.last_res.valid, GS.last_res.in_deadband,
        GS.last_meta.imnumber, GS.last_res.x, GS.last_res.y,
        GS.last_res.dx_arcsec, GS.last_res.dy_arcsec,
        GS.last_res.fwhm_arcsec, GS.last_res.snr,
        u_rem, v_rem, plugin_mgr_is_offloading());
    pthread_mutex_unlock(&state_mtx);
    sl_sock_sendstrmessage(s, buf);
    return RESULT_SILENCE;
}

static sl_sock_hitem_t sock_handlers[] = {
    {h_guide,      "guide",     "enable/disable closed-loop guiding (0/1)", &guiding_enabled},
    {h_mode,       "mode",      "guiding mode (0=free, 1=slit, 2=slit+offaxis)", &mode},
    {h_reacquire,  "reacquire", "force full-frame star re-acquisition", NULL},
    {h_ref,        "ref",       "get/set target reference X,Y pixels", NULL},
    {h_center,     "center",    "center local corrector actuator", NULL},
    {h_exptime,    "exptime",   "set/get camera exposure time (s)", NULL},
    {h_calcorr,    "calcorr",   "run 4-point matrix calibration for local corrector", NULL},
    {h_caltel,     "caltel",    "run 4-point matrix calibration for telescope drives", NULL},
    {h_PID,        "kp",        "PID proportional gain", &dkp},
    {h_PID,        "ki",        "PID integral gain", &dki},
    {h_PID,        "kd",        "PID derivative gain", &dkd},
    {h_plugin_cmd, "corr",      "forward command to local corrector plugin", NULL},
    {h_plugin_cmd, "tel",       "forward command to telescope plugin", NULL},
    {h_status,     "status",    "query current guider telemetry", NULL},
    {NULL, NULL, NULL, NULL}
};

// Blocking 4-point calibration sequence executed in main acquisition thread
static void run_calibration(
    cal_target_e target, size_t *last_imnum,
    float **buf, size_t *cap, frame_meta_t *meta
) {
    bool is_corr = (target == CAL_CORRECTOR);
    const char *label = is_corr ? "corrector" : "telescope";
    double step = G.cal_step;
    DBG("Starting 4-point calibration for %s (step=%.2f)", label, step);
    LOGMSG("Starting 4-point calibration for %s (step=%.2f)", label, step);

    // Measure baseline position
    track_result_t r0 = {0};
    if (!shm_grab_full_float(last_imnum, 3000, buf, cap, meta) ||
        !tracker_process_frame(*buf, meta->full_w, meta->full_h, 0, 0, true, &r0) || !r0.valid) {
        WARNX("Calibration aborted: cannot measure baseline star position");
        LOGWARN("Calibration aborted: cannot measure baseline star position");
        return;
    }

    const double probes[4][2] = {
        { step, 0.0 }, { -2.0 * step, 0.0 },
        { step, step }, { 0.0, -2.0 * step }
    };
    double meas_x[4] = {0}, meas_y[4] = {0};

    for (int i = 0; i < 4 && running; i++) {
        bool ok = is_corr ? plugin_mgr_move_corr_raw(probes[i][0], probes[i][1])
                          : plugin_mgr_move_tel_raw(probes[i][0], probes[i][1]);
        if (!ok) {
            WARNX("Calibration move %d failed for %s", i, label);
            LOGWARN("Calibration move %d failed for %s", i, label);
            return;
        }
        // Wait for actuator settle
        double t0 = sl_dtime();
        while (running && (sl_dtime() - t0) < 10.0) {
            actuator_state_t st = is_corr ? plugin_mgr_corr_state() : plugin_mgr_tel_state();
            if (st == ACT_READY) break;
            usleep(20000);
        }
        track_result_t ri = {0};
        if (!shm_grab_full_float(last_imnum, 3000, buf, cap, meta) ||
            !tracker_process_frame(*buf, meta->full_w, meta->full_h, 0, 0, true, &ri) || !ri.valid) {
            LOGWARN("Calibration frame %d lost target", i);
            WARNX("Calibration frame %d lost target", i);
            return;
        }
        meas_x[i] = ri.dx_arcsec;
        meas_y[i] = ri.dy_arcsec;
    }

    // Return V axis to zero
    if (is_corr) plugin_mgr_move_corr_raw(0.0, step);
    else plugin_mgr_move_tel_raw(0.0, step);

    double dx_u = 0.5 * (meas_x[0] - meas_x[1]);
    double dy_u = 0.5 * (meas_y[0] - meas_y[1]);
    double dx_v = 0.5 * (meas_x[2] - meas_x[3]);
    double dy_v = 0.5 * (meas_y[2] - meas_y[3]);

    calib_matrix_t mat = {0};
    if (compute_inv_matrix(step, dx_u, dy_u, step, dx_v, dy_v, &mat)) {
        if (is_corr) plugin_mgr_set_corr_matrix(&mat);
        else plugin_mgr_set_tel_matrix(&mat);
        DBG("Calibration succeeded");
        LOGMSG("Calibration succeeded for %s: M=[%.4f, %.4f; %.4f, %.4f]",
               label, mat.m00, mat.m01, mat.m10, mat.m11);
    } else {
        WARNX("Calibration singular matrix for %s (det ~ 0)", label);
        LOGERR("Calibration singular matrix for %s (det ~ 0)", label);
    }
}

int main(int argc, char **argv) {
    sl_init();
    parse_args(&argc, &argv);
    if (G.pidfile) {
        sl_check4running(argv[0], G.pidfile);
    }
    if (G.logfile) {
        OPENLOG(G.logfile, (sl_loglevel_e)G.loglevel, 1);
    }
    if (G.daemonize) {
        if (sl_daemonize_fork() != 0) ERRX("Failed to daemonize");
    }
    signal(SIGINT, sig_handler);
    signal(SIGTERM, sig_handler);
    signal(SIGQUIT, sig_handler);
    signal(SIGPIPE, SIG_IGN);
    GS.mode = mode.val = G.mode;
    GS.kp = dkp.val = G.kp;
    GS.ki = dki.val = G.ki;
    GS.kd = dkd.val = G.kd;
    if (!tracker_init()) ERRX("Failed to initialize tracker");
    if (!plugin_mgr_init()) WARNX("One or more actuator plugins failed to load");
    if (!shm_client_init()) {
        plugin_mgr_close();
        tracker_free();
        ERRX("Failed to initialize ccd_capture SHM client");
    }
    sl_sock_t *unix_srv = sl_sock_run_server(SOCKT_UNIX, G.sockpath, 4096, sock_handlers);
    sl_sock_t *net_srv = NULL;
    if (G.netport > 0) {
        char pbuf[32];
        snprintf(pbuf, sizeof(pbuf), "%d", G.netport);
        net_srv = sl_sock_run_server(SOCKT_NET, pbuf, 4096, sock_handlers);
    }
    float *img_buf = NULL;
    size_t img_cap = 0;
    size_t last_imnum = 0;
    frame_meta_t meta = {0};
    LOGMSG("guiderd main loop started");
    while (running) {
        pthread_mutex_lock(&state_mtx);
        bool do_reacq = GS.reacquire_req;
        GS.reacquire_req = false;
        cal_target_e do_cal = GS.cal_req;
        GS.cal_req = CAL_NONE;
        pthread_mutex_unlock(&state_mtx);
        if (do_reacq) {
            tracker_reset();
        }
        if (do_cal != CAL_NONE) {
            run_calibration(do_cal, &last_imnum, &img_buf, &img_cap, &meta);
            continue;
        }
        int rx0 = 0, ry0 = 0, rw = 0, rh = 0;
        bool use_roi = tracker_get_next_roi(meta.full_w, meta.full_h, &rx0, &ry0, &rw, &rh);
        int ox0 = 0, oy0 = 0, ow = 0, oh = 0;
        bool got = shm_grab_roi_float(
            &last_imnum, 500,
            use_roi ? rx0 : 0, use_roi ? ry0 : 0,
            use_roi ? rw : 0, use_roi ? rh : 0,
            &img_buf, &img_cap,
            &ox0, &oy0, &ow, &oh, &meta
            );
        if (!got) continue;
        track_result_t res = {0};
        bool tracked = tracker_process_frame(img_buf, ow, oh, ox0, oy0, !use_roi, &res);
        pthread_mutex_lock(&state_mtx);
        GS.last_res = res;
        GS.last_meta = meta;
        bool active = (GS.guiding_enabled != 0);
        double kp = GS.kp, ki = GS.ki, kd = GS.kd;
        pthread_mutex_unlock(&state_mtx);
        if (tracked && res.valid && active) {
            double now = sl_dtime();
            double dt = (GS.prev_time > 0.0) ? (now - GS.prev_time) : meta.exptime;
            if (dt <= 0.0 || dt > 5.0) dt = 0.1;
            GS.int_x = clamp_val(GS.int_x + res.dx_arcsec * dt, G.max_step_arcsec);
            GS.int_y = clamp_val(GS.int_y + res.dy_arcsec * dt, G.max_step_arcsec);
            double der_x = (GS.prev_time > 0.0) ? ((res.dx_arcsec - GS.prev_dx) / dt) : 0.0;
            double der_y = (GS.prev_time > 0.0) ? ((res.dy_arcsec - GS.prev_dy) / dt) : 0.0;
            double corr_x = clamp_val(kp * res.dx_arcsec + ki * GS.int_x + kd * der_x, G.max_step_arcsec);
            double corr_y = clamp_val(kp * res.dy_arcsec + ki * GS.int_y + kd * der_y, G.max_step_arcsec);
            GS.prev_dx = res.dx_arcsec;
            GS.prev_dy = res.dy_arcsec;
            GS.prev_time = now;
            guide_telemetry_t tel = {
                .dx_arcsec = res.dx_arcsec,
                .dy_arcsec = res.dy_arcsec,
                .fwhm_arcsec = res.fwhm_arcsec,
                .snr = res.snr,
                .on_slit = (GS.mode != GUIDE_MODE_FREE)
            };
            plugin_mgr_apply(corr_x, corr_y, &tel);
        } else if (res.in_deadband) {
            // Star centered inside slit; reset derivative memory while holding
            GS.prev_time = 0.0;
        }
    }
    LOGMSG("guiderd shutting down...");
    if (unix_srv) sl_sock_delete(&unix_srv);
    if (net_srv) sl_sock_delete(&net_srv);
    free(img_buf);
    shm_client_close();
    plugin_mgr_close();
    tracker_free();
    if (G.pidfile) unlink(G.pidfile);
    return 0;
}
