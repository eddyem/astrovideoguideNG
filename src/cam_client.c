/*
 * This file is part of the astrovideoguideNG project.
 * Copyright 2026 Edward V. Emelianov <edward.emelianoff@gmail.com>.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hso that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/shm.h>
#include <time.h>
#include <unistd.h>
#include <usefull_macros.h>
#include <ccdcapture.h>

#include "guider_types.h"
#include "cam_client.h"

#define DEFAULT_SHM_KEY 7777777
#define STRBUFSZ        256

static struct {
    int sock;
    sl_ringbuffer_t *cbuf;
    cc_IMG *shm;
    float orig_exptime;
    bool has_orig_exptime;
    bool initialized;
} SC = {
    .sock = -1,
    .cbuf = NULL,
    .shm = NULL,
    .orig_exptime = -1.0f,
    .has_orig_exptime = false,
    .initialized = false
};

// Drain any asynchronous or residual lines in cbuf
static void drain_server_buf() {
    if (SC.sock < 0 || !SC.cbuf) return;
    while (cc_read2rb(SC.sock, SC.cbuf) > 0) sl_RB_clearbuf(SC.cbuf);
}

/**
 * @brief shm_send_raw_cmd - send raw command (getter/setter)
 * @param cmd - command
 * @param ans - (maybe NULL) - answer buffer
 * @return false if failed (e.g. received non-OK for setter or string without "cmd=..." for getter)
 */
bool shm_send_raw_cmd(const char *cmd, sl_ringbuffer_t *ans) {
    if (SC.sock < 0 || !SC.cbuf || !cmd) return false;
    static sl_ringbuffer_t *RB = NULL;
    if(!RB){
        RB = sl_RB_new(BUFSIZ);
        if(!RB && !ans) return false;
    }

    drain_server_buf();
    if(!ans) ans = RB;

    cc_hresult res = cc_sendcommand(SC.sock, ans, cmd);
    if(res == CC_RESULT_OK) return true;

    const char *strres = cc_hresult2str(res);

    LOGWARN("ccd_capture rejected '%s': %s", cmd, strres);
    WARNX("ccd_capture rejected '%s': %s", cmd, strres);
    return false;
}

bool shm_set_infty(int enable) {
    if (SC.sock < 0 || !SC.cbuf) return false;
    drain_server_buf();
    cc_hresult res = cc_setint(SC.sock, SC.cbuf, CC_CMD_INFTY, enable ? 1 : 0);
    if (CC_RESULT_OK != res) {
        WARN("Failed %s=%d (result: %s)", CC_CMD_INFTY, enable ? 1 : 0, cc_hresult2str(res));
        LOGWARN("Failed to set %s=%d (result: %s)", CC_CMD_INFTY, enable ? 1 : 0, cc_hresult2str(res));
        return false;
    }
    return true;
}

static float exptime_cur = 0.f;
float shm_get_exptime(){ return exptime_cur; }

bool shm_set_exptime(float exptime_sec) {
    if (SC.sock < 0 || !SC.cbuf || exptime_sec <= 0.0f) return false;
    drain_server_buf();
    if (CC_RESULT_OK != cc_setfloat(SC.sock, SC.cbuf, CC_CMD_EXPOSITION, exptime_sec)) {
        LOGWARN("Failed to set %s=%.6f", CC_CMD_EXPOSITION, exptime_sec);
        return false;
    }
    exptime_cur = exptime_sec;
    return true;
}

bool shm_set_bitdepth(int bits) {
    if (SC.sock < 0 || !SC.cbuf) return false;
    if (bits != 8 && bits != 16) {
        LOGWARN("Unsupported bit depth %d (expected 8 or 16)", bits);
        return false;
    }
    drain_server_buf();
    int lowres = (bits == 8) ? 1 : 0;
    if (CC_RESULT_OK != cc_setint(SC.sock, SC.cbuf, CC_CMD_8BIT, lowres)) {
        LOGWARN("Failed to set %s=%d", CC_CMD_8BIT, lowres);
        return false;
    }
    return true;
}

bool shm_set_hw_roi(int x0, int y0, int x1, int y1) {
    if (SC.sock < 0 || !SC.cbuf) return false;
    char buf[64], cmd[64];

    if (x0 < 0 || y0 < 0 || x1 <= x0 || y1 <= y0) { // Reset to full frame using maxformat response
        sl_ringbuffer_t *rb = sl_RB_new(512);
        if(!rb) return false;
        if(!shm_send_raw_cmd(CC_CMD_FRAMEMAX, rb) || !sl_RB_readline(rb, buf, sizeof(buf)-1)){
            sl_RB_delete(&rb);
            return false;
        }
        sl_RB_delete(&rb);
        char *eq = strchr(buf, '=');
        if(eq){
            snprintf(cmd, sizeof(cmd), "%s=%s", CC_CMD_FRAMEFORMAT, eq + 1);
        }else return false;
    }else snprintf(cmd, sizeof(cmd), "%s=%d,%d,%d,%d", CC_CMD_FRAMEFORMAT, x0, y0, x1, y1);
    return shm_send_raw_cmd(cmd, NULL);
}

bool shm_client_init(void) {
    if (SC.initialized) return true;

    // 1. Initialize semaphore before any SHM locking
    cc_init_sem(0);

    // 2. Open ccd_capture command socket (INET if port given, else UNIX socket)
    if (G.ccd_node) {
        SC.sock = cc_open_socket(FALSE, G.ccd_node, G.ccd_port, G.ccd_port != NULL);
    } else {
        SC.sock = cc_open_socket(FALSE, NULL, NULL, FALSE);
    }
    if (SC.sock < 0) {
        LOGERR("Cannot open ccd_capture command socket (node=%s, port=%s)",
               G.ccd_node ? G.ccd_node : "default", G.ccd_port ? G.ccd_port : "UNIX");
        WARNX("Cannot open ccd_capture command socket");
        return false;
    }

    SC.cbuf = sl_RB_new(BUFSIZ);
    if(!SC.cbuf){
        LOGERR("Failed to allocate cc_strbuff");
        close(SC.sock);
        SC.sock = -1;
        return false;
    }

    // 3. Query shared memory key from server (fallback to DEFAULT_SHM_KEY)
    int shmemkey = DEFAULT_SHM_KEY;
    if (CC_RESULT_OK == cc_getint(SC.sock, SC.cbuf, CC_CMD_SHMEMKEY, &shmemkey)) {
        LOGMSG("Got ccd_capture SHM key: %d", shmemkey);
    } else {
        LOGWARN("Could not read %s from server, using fallback %d", CC_CMD_SHMEMKEY, DEFAULT_SHM_KEY);
        shmemkey = DEFAULT_SHM_KEY;
    }

    // 4. Attach to shared memory segment
    SC.shm = cc_getshm(shmemkey, 0);
    if (!SC.shm) {
        LOGERR("Cannot attach to ccd_capture SHM segment (key=%d)", shmemkey);
        WARNX("Cannot attach to ccd_capture SHM segment (key=%d)", shmemkey);
        sl_RB_delete(&SC.cbuf);
        close(SC.sock);
        SC.sock = -1;
        return false;
    }

    // 5. Stop active continuous loop and cancel current exposure before reconfiguring
    shm_set_infty(0);
    cc_setint(SC.sock, SC.cbuf, CC_CMD_EXPSTATE, CAMERA_IDLE);

    // Save original exposure time to restore it on exit
    if (CC_RESULT_OK == cc_getfloat(SC.sock, SC.cbuf, CC_CMD_EXPOSITION, &SC.orig_exptime)) {
        SC.has_orig_exptime = true;
    }

    // 6. Configure bit depth (8/16 bit), hardware ROI, and exposure time
    shm_set_bitdepth(G.bitdepth);
    shm_set_hw_roi(G.cam_x0, G.cam_y0, G.cam_x1, G.cam_y1);
    if (G.exptime > 0.0) {
        shm_set_exptime((float)G.exptime);
    }

    // 7. Start continuous video capture loop (infty=1)
    if (!shm_set_infty(1)) {
        LOGERR("Failed to enable continuous capture (%s=1)", CC_CMD_INFTY);
        WARNX("Failed to enable continuous capture (%s=1)", CC_CMD_INFTY);
        shmdt(SC.shm);
        SC.shm = NULL;
        sl_RB_delete(&SC.cbuf);
        close(SC.sock);
        SC.sock = -1;
        return false;
    }

    SC.initialized = true;
    LOGMSG("ccd_capture client initialized (bitdepth=%d, exptime=%.4fs, infty=1)",
           G.bitdepth, G.exptime);
    return true;
}

void shm_client_close(void) {
    if (SC.sock >= 0 && SC.cbuf) {
        LOGMSG("Stopping ccd_capture continuous mode (%s=0)", CC_CMD_INFTY);
        if (!shm_set_infty(0)) {
            WARNX("Failed to clear %s on exit", CC_CMD_INFTY);
        }
        if (SC.has_orig_exptime && SC.orig_exptime > 0.0f) {
            cc_setfloat(SC.sock, SC.cbuf, CC_CMD_EXPOSITION, SC.orig_exptime);
        }
    }
    if (SC.shm) {
        shmdt(SC.shm);
        SC.shm = NULL;
    }
    if (SC.cbuf) {
        sl_RB_delete(&SC.cbuf);
    }
    if (SC.sock >= 0) {
        close(SC.sock);
        SC.sock = -1;
    }
    SC.initialized = false;
}

static inline void sleep_ms(int ms) {
    struct timespec ts = {
        .tv_sec = ms / 1000,
        .tv_nsec = (long)(ms % 1000) * 1000000L
    };
    nanosleep(&ts, NULL);
}

bool shm_grab_roi_float(
    size_t *last_imnumber,
    int timeout_ms,
    int req_x0, int req_y0, int req_w, int req_h,
    float **dst_buf, size_t *dst_cap,
    int *out_x0, int *out_y0, int *out_w, int *out_h,
    frame_meta_t *meta
    ) {
    if (!SC.shm || !dst_buf || !dst_cap) return false;

    double deadline = sl_dtime() + (double)timeout_ms * 1e-3;
    size_t prev_num = last_imnumber ? *last_imnumber : 0;

    while (1) {
        if (!cc_lock_shm(0)) {
            LOGERR("cc_lock_shm failed");
            return false;
        }

        size_t cur_num = SC.shm->imnumber;
        int full_w = SC.shm->w;
        int full_h = SC.shm->h;
        int bitpix = SC.shm->bitpix;

        if (cur_num != prev_num && full_w > 0 && full_h > 0 && (bitpix == 8 || bitpix == 16)) {
            // Clamp requested ROI to frame bounds
            int x0 = 0, y0 = 0, w = full_w, h = full_h;
            if (req_w > 0 && req_h > 0) {
                x0 = (req_x0 < 0) ? 0 : req_x0;
                y0 = (req_y0 < 0) ? 0 : req_y0;
                if (x0 >= full_w) x0 = full_w - 1;
                if (y0 >= full_h) y0 = full_h - 1;
                w = (x0 + req_w > full_w) ? (full_w - x0) : req_w;
                h = (y0 + req_h > full_h) ? (full_h - y0) : req_h;
            }

            size_t needed = (size_t)w * (size_t)h;
            if (*dst_cap < needed) {
                float *nbuf = realloc(*dst_buf, needed * sizeof(float));
                if (!nbuf) {
                    cc_unlock_shm(0);
                    LOGERR("Out of memory allocating %zu floats for ROI", needed);
                    return false;
                }
                *dst_buf = nbuf;
                *dst_cap = needed;
            }

    // Pixel payload starts immediately after cc_IMG header in SHM
            const uint8_t *payload = (const uint8_t *)SC.shm + sizeof(cc_IMG);
            float *out = *dst_buf;
            if (bitpix == 8) {
                const uint8_t *src = payload;
                for (int y = 0; y < h; y++) {
                    const uint8_t *row = src + (size_t)(y0 + y) * (size_t)full_w + x0;
                    float *dst_row = out + (size_t)y * (size_t)w;
                    for (int x = 0; x < w; x++) {
                        dst_row[x] = (float)row[x];
                    }
                }
            } else {
                const uint16_t *src = (const uint16_t *)payload;
                for (int y = 0; y < h; y++) {
                    const uint16_t *row = src + (size_t)(y0 + y) * (size_t)full_w + x0;
                    float *dst_row = out + (size_t)y * (size_t)w;
                    for (int x = 0; x < w; x++) {
                        dst_row[x] = (float)row[x];
                    }
                }
            }
            if (meta) {
                meta->imnumber = cur_num;
                meta->timestamp = SC.shm->timestamp;
                meta->full_w = full_w;
                meta->full_h = full_h;
                meta->bitpix = bitpix;
                meta->exptime = SC.shm->exposure_time;
                meta->pix_x_um = SC.shm->pixel_x;
                meta->pix_y_um = SC.shm->pixel_y;
            }
            cc_unlock_shm(SC.shm);
            if (last_imnumber) *last_imnumber = cur_num;
            if (out_x0) *out_x0 = x0;
            if (out_y0) *out_y0 = y0;
            if (out_w) *out_w = w;
            if (out_h) *out_h = h;
            return true;
        }
        cc_unlock_shm(SC.shm);
        if (timeout_ms <= 0 || sl_dtime() >= deadline) {
            return false;
        }
        sleep_ms(1);
    }
}
bool shm_grab_full_float(
    size_t *last_imnumber,
    int timeout_ms,
    float **dst_buf, size_t *dst_cap,
    frame_meta_t *meta
    ) {
    return shm_grab_roi_float(
        last_imnumber, timeout_ms,
        0, 0, 0, 0,
        dst_buf, dst_cap,
        NULL, NULL, NULL, NULL,
        meta
        );
}
