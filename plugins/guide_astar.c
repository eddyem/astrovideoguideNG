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


#include <ccdcapture.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>
#include <usefull_macros.h>

#include "guider_plugin.h"

#define STRBUFSZ 256
#define LOCK_PATH "/tmp/guider_astar_sync.lock"

typedef struct {
    int sock;
    sl_ringbuffer_t *cbuf;
    int lock_fd;

    // Connection settings
    char *node;
    char *port;

    // Linear mapping: [d_xc; d_yc] = scale * R(angle_deg) * [du; dv]
    double scale_x;
    double scale_y;
    double angle_deg;
    double m00, m01, m10, m11;

    // Travel limit simulation (<= 0 means unlimited, e.g. telescope drives)
    double limit_u;
    double limit_v;
    double pos_u;
    double pos_v;

    // Simulated slew dynamics
    double slew_speed;      // Actuator units per second (<= 0 = instant)
    double busy_until;      // Timestamp when current simulated move finishes
} astar_sim_t;

static astar_sim_t SIM = {
    .sock = -1,
    .cbuf = NULL,
    .lock_fd = -1,
    .node = NULL,
    .port = NULL,
    .scale_x = 1.0,
    .scale_y = 1.0,
    .angle_deg = 0.0,
    .limit_u = 0.0,
    .limit_v = 0.0,
    .pos_u = 0.0,
    .pos_v = 0.0,
    .slew_speed = 0.0,
    .busy_until = 0.0
};

static void rebuild_matrix(void) {
    double rad = SIM.angle_deg * M_PI / 180.0, c, s;
    sincos(rad, &s, &c);
    SIM.m00 =  SIM.scale_x * c;
    SIM.m01 = -SIM.scale_x * s;
    SIM.m10 =  SIM.scale_y * s;
    SIM.m11 =  SIM.scale_y * c;
}

static void drain_buf(void) {
    if (SIM.sock < 0 || !SIM.cbuf) return;
    while (cc_read2rb(SIM.sock, SIM.cbuf) > 0) sl_RB_clearbuf(SIM.cbuf);
}

// Query integer custom plugin parameter from ccd_capture ("plugincmd=<key>")
static bool astar_get_int(const char *key, int *val) {
    if (SIM.sock < 0 || !SIM.cbuf || !key || !val){
        DBG("Wrong args");
        return false;
    }
    DBG("GET INT '%s'", key);
    drain_buf();

    char cmd[128];
    snprintf(cmd, sizeof(cmd), "%s=%s", CC_CMD_PLUGINCMD, key);

    if(CC_RESULT_OK == cc_getint(SIM.sock, SIM.cbuf, cmd, val)) return true;
    DBG("Err: can't send '%s'", cmd);
    return false;
}

// Set integer custom plugin parameter ("plugincmd=<key>=<val>")
static bool astar_set_int(const char *key, int val) {
    DBG("Setter: %s=%d", key, val);
    if (SIM.sock < 0 || !SIM.cbuf || !key) return false;
    drain_buf();

    char cmd[128];
    snprintf(cmd, sizeof(cmd), "%s=%s", CC_CMD_PLUGINCMD, key);
    if(CC_RESULT_OK == cc_setint(SIM.sock, SIM.cbuf, cmd, val)) return true;
    DBG("Err: can't send '%s'", cmd);
    return false;
}

// Atomically shift astar's (xc, yc) by (d_xc, d_yc) pixels
static bool apply_astar_shift(double d_xc, double d_yc) {
    int shift_x = (int)llround(d_xc);
    int shift_y = (int)llround(d_yc);
    if (shift_x == 0 && shift_y == 0) return true;

    DBG("Astar shift for %d/%d", shift_x, shift_y);

    if (SIM.lock_fd >= 0) flock(SIM.lock_fd, LOCK_EX);

    int cur_xc = 0, cur_yc = 0;
    bool ok = astar_get_int("xc", &cur_xc) && astar_get_int("yc", &cur_yc);
    if (ok) {
        ok = astar_set_int("xc", cur_xc + shift_x) &&
             astar_set_int("yc", cur_yc + shift_y);
    }

    if (SIM.lock_fd >= 0) flock(SIM.lock_fd, LOCK_UN);
    return ok;
}

static int sim_init(const char *args) {
    // Reset defaults before parsing suboptions
    FREE(SIM.node);
    FREE(SIM.port);
    SIM.scale_x = 1.0;
    SIM.scale_y = 1.0;
    SIM.angle_deg = 0.0;
    SIM.limit_u = 0.0;
    SIM.limit_v = 0.0;
    SIM.pos_u = 0.0;
    SIM.pos_v = 0.0;
    SIM.slew_speed = 0.0;
    SIM.busy_until = 0.0;

    if (args && *args) {
        char *argcopy = strdup(args);
        if (!argcopy){
            WARN("strdup()");
            return -1;
        }

        sl_suboption_t subopts[] = {
            {"node",   NEED_ARG, arg_string, APTR(&SIM.node)},
            {"port",   NEED_ARG, arg_string, APTR(&SIM.port)},
            {"scalex", NEED_ARG, arg_double, APTR(&SIM.scale_x)},
            {"scaley", NEED_ARG, arg_double, APTR(&SIM.scale_y)},
            {"angle",  NEED_ARG, arg_double, APTR(&SIM.angle_deg)},
            {"limu",   NEED_ARG, arg_double, APTR(&SIM.limit_u)},
            {"limv",   NEED_ARG, arg_double, APTR(&SIM.limit_v)},
            {"speed",  NEED_ARG, arg_double, APTR(&SIM.slew_speed)},
            {NULL, 0, 0, NULL}
        };

        if (!sl_get_suboption(argcopy, subopts)) {
            WARNX("guide_astar: failed to parse suboptions '%s'", args);
            LOGWARN("guide_astar: failed to parse suboptions '%s'", args);
        }
        free(argcopy);
    }

    rebuild_matrix();

    DBG("Open lock file");
    SIM.lock_fd = open(LOCK_PATH, O_CREAT | O_RDWR, 0666);

    if (SIM.node) {
        DBG("Open socket %s:%s", SIM.node, SIM.port);
        SIM.sock = cc_open_socket(FALSE, SIM.node, SIM.port, SIM.port != NULL);
    } else {
        DBG("Open default socket");
        SIM.sock = cc_open_socket(FALSE, NULL, NULL, FALSE);
    }
    if (SIM.sock < 0) {
        WARN("Can't open socket");
        LOGERR("guide_astar: failed to connect to ccd_capture socket");
        return -1;
    }

    SIM.cbuf = sl_RB_new(BUFSIZ);
    if (!SIM.cbuf) {
        WARNX("Can't allocate string buffer");
        close(SIM.sock);
        SIM.sock = -1;
        return -1;
    }

    // Verify that astar commands "xc" and "yc" are available
    int test_xc = 0, test_yc = 0;
    if (!astar_get_int("xc", &test_xc) || !astar_get_int("yc", &test_yc)) {
        LOGERR("guide_astar: ccd_capture camera plugin does not support astar 'xc'/'yc'");
        sl_RB_delete(&SIM.cbuf);
        close(SIM.sock);
        SIM.sock = -1;
        return -1;
    }

    DBG("guide_astar initialized");
    LOGMSG("guide_astar initialized: astar center=(%d,%d), scale=(%.3f,%.3f), angle=%.1f deg, lim=(%.1f,%.1f)",
           test_xc, test_yc, SIM.scale_x, SIM.scale_y, SIM.angle_deg, SIM.limit_u, SIM.limit_v);
    return 0;
}

static void sim_close(void) {
    if (SIM.cbuf) sl_RB_delete(&SIM.cbuf);
    if (SIM.sock >= 0) {
        close(SIM.sock);
        SIM.sock = -1;
    }
    if (SIM.lock_fd >= 0) {
        close(SIM.lock_fd);
        SIM.lock_fd = -1;
    }
    FREE(SIM.node);
    FREE(SIM.port);
}

static actuator_state_t sim_get_state(void) {
    if (SIM.sock < 0) return ACT_DISCONNECTED;
    if (SIM.busy_until > 0.0 && sl_dtime() < SIM.busy_until) {
        return ACT_MOVING;
    }
    if ((SIM.limit_u > 0.0 && fabs(SIM.pos_u) >= SIM.limit_u) ||
        (SIM.limit_v > 0.0 && fabs(SIM.pos_v) >= SIM.limit_v)) {
        return ACT_LIMIT_REACHED;
    }
    return ACT_READY;
}

static bool sim_move_rel(double du, double dv) {
    if (SIM.sock < 0) return false;
    if (sim_get_state() == ACT_MOVING){
        DBG("Still moving");
        return false;
    }

    DBG("relative moving for du=%g, dv=%g", du, dv);

    double req_u = du;
    double req_v = dv;

    // Clamp motion if travel limits are configured
    if (SIM.limit_u > 0.0) {
        double next_u = SIM.pos_u + req_u;
        if (next_u > SIM.limit_u) req_u = SIM.limit_u - SIM.pos_u;
        else if (next_u < -SIM.limit_u) req_u = -SIM.limit_u - SIM.pos_u;
    }
    if (SIM.limit_v > 0.0) {
        double next_v = SIM.pos_v + req_v;
        if (next_v > SIM.limit_v) req_v = SIM.limit_v - SIM.pos_v;
        else if (next_v < -SIM.limit_v) req_v = -SIM.limit_v - SIM.pos_v;
    }

    double d_xc = SIM.m00 * req_u + SIM.m01 * req_v;
    double d_yc = SIM.m10 * req_u + SIM.m11 * req_v;

    if (!apply_astar_shift(d_xc, d_yc)) return false;

    SIM.pos_u += req_u;
    SIM.pos_v += req_v;

    if (SIM.slew_speed > 0.0) {
        double dist = hypot(req_u, req_v);
        SIM.busy_until = sl_dtime() + (dist / SIM.slew_speed);
    }

    return true;
}

static bool sim_center(void) {
    return sim_move_rel(-SIM.pos_u, -SIM.pos_v);
}

static bool sim_get_headroom(double *u_rem, double *v_rem) {
    if (SIM.limit_u <= 0.0 && SIM.limit_v <= 0.0) return false;
    if (u_rem) {
        *u_rem = (SIM.limit_u > 0.0) ? fmax(0.0, 1.0 - fabs(SIM.pos_u) / SIM.limit_u) : 1.0;
    }
    if (v_rem) {
        *v_rem = (SIM.limit_v > 0.0) ? fmax(0.0, 1.0 - fabs(SIM.pos_v) / SIM.limit_v) : 1.0;
    }
    return true;
}

static int sim_custom_cmd(const char *cmd, char *ans, size_t anslen) {
    if (!cmd || !ans || anslen == 0) return -1;

    DBG("Custom command: %s", cmd);
    // `pos` and `resetpos` are for THIS common use
    if (strcmp(cmd, "pos") == 0) {
        snprintf(ans, anslen, "pos_u=%.2f pos_v=%.2f", SIM.pos_u, SIM.pos_v);
        return 0;
    }
    if (strcmp(cmd, "resetpos") == 0) {
        SIM.pos_u = 0.0;
        SIM.pos_v = 0.0;
        snprintf(ans, anslen, "OK");
        return 0;
    }

    // Forward arbitrary `astar` commands ("vx=0.5", "fwhm=1.2", etc.) directly to ccd_capture
    char buf[256];
    int l = snprintf(buf, sizeof(buf), "%s=%s", CC_CMD_PLUGINCMD, cmd);
    if(l >= 255){
        buf[255] = 0;
        l = 255;
    }
    drain_buf();

    cc_hresult res = cc_sendcommand(SIM.sock, SIM.cbuf, cmd);
    if(res != CC_RESULT_OK || !sl_RB_readline(SIM.cbuf, ans, anslen-1)){
        snprintf(ans, anslen, "FAIL");
        return -1;
    }
    return 0;
}

guide_actuator_t guider_actuator_entry = {
    .api_version      = GUIDER_PLUGIN_API_VERSION,
    .name             = "astar_simulator",
    .init             = sim_init,
    .close            = sim_close,
    .get_state        = sim_get_state,
    .move_rel         = sim_move_rel,
    .center           = sim_center,
    .get_headroom     = sim_get_headroom,
    .update_telemetry = NULL,
    .custom_cmd = sim_custom_cmd
};
