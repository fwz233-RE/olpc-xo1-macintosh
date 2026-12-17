/*
 * xo1_music.c - Authentic 1984 1-bit Macintosh NetEase Cloud Music Desk Accessory
 *
 * Features:
 *   - Pure 1-bit monochrome (black/white + 50% stipple + Atkinson 1984 vinyl album art)
 *   - Classic 1984 pinstripe titlebar, close box, spinning vinyl turntable + animated tonearm
 *   - Live search, Hot/Soaring/Daily/Liked tabs, synced LRC lyrics, 1-bit QR code login
 *   - Background playback via ncm-backend.py + mpg123 (music continues after [Esc]!)
 *   - XGrabKeyboard isolation + seamless voice/text integration with 1984 Macintosh Assistant
 */

#define _GNU_SOURCE
#include "xo1_music.h"
#include "xo1_shell.h"
#include "xo1_shm.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <sys/wait.h>
#include <linux/input.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/cursorfont.h>

#define MU_W 860
#define MU_H 640
#define MU_X ((1200 - MU_W) / 2)
#define MU_Y ((900  - MU_H) / 2)

#define WHT 0xFFFF
#define BLK 0x0000

#define SF_REG_13  0
#define SF_REG_15  1
#define SF_BOLD_13 2
#define SF_BOLD_15 3
#define SF_BOLD_18 4
#define SF_BOLD_22 5
#define SF_MONO_13 6
#define SF_MONO_15 7

#define MAX_TRACKS 40
#define MAX_LRC    120
#define VIS_ROWS   11

typedef struct { int x, y, w, h; } MuRect;
static inline int mu_in(int px, int py, MuRect r) {
    return px >= r.x && px < r.x + r.w && py >= r.y && py < r.y + r.h;
}

typedef struct {
    int id;
    int dur;
    int vip;
    char name[96];
    char artist[80];
} TrackItem;

/* X11 & Framebuffer */
static Display *mu_dpy = NULL;
static int mu_scr = 0;
static Window mu_root = 0;
static Window mu_win = 0;
static GC mu_gc = 0;
static XoShmBuf mu_surf;
static uint16_t *mu_fb = NULL;
static MacMusicAPI mu_api;

static int mu_open = 0;
static int mu_shift = 0;
static int mu_ctrl = 0;

/* Backend Pipe */
static pid_t ncm_pid = -1;
static int ncm_in_fd = -1;
static int ncm_out_fd = -1;
static char ncm_rx[65536];
static int ncm_rx_len = 0;

/* Music State (persists in background when window is closed!) */
static int mu_logged_in = 0;
static char mu_user[64] = "";

static int cur_tab = 0; /* 0=Hot/Daily, 1=Soar, 2=Liked/Classics, 3=Lyrics, 4=QR */
static char list_title[96] = "NetEase Hot Chart";
static TrackItem tracks[MAX_TRACKS];
static int num_tracks = 0;
static int sel_idx = 0;
static int list_top = 0;
static int play_idx = -1;

static int is_playing = 0;
static int is_paused = 0;
static int play_mode = 0; /* 0=Seq, 1=Shuf, 2=Rep1 */
static int cur_sec = 0;
static int dur_sec = 0;
static char now_name[96] = "No Track Playing";
static char now_artist[80] = "Pick a song or search on the right";
static char cur_lrc[160] = "";
static char next_lrc[160] = "";
static char status_msg[160] = "Ready - music keeps playing after [Esc]";

/* Full Synced Lyrics */
static char lrc_lines[MAX_LRC][140];
static int num_lrc_lines = 0;
static int cur_lrc_idx = -1;

/* 160x160 Atkinson 1-bit Album Cover */
static uint8_t cover_bits[20 * 160];
static int cover_valid = 0;

/* QR Code Login State */
static int qr_size = 0;
static char qr_bits[4096];
static char qr_status[140] = "Click QR Login to scan with NetEase Cloud Music App";

/* Search Box */
static char search_buf[128] = "";
static int search_len = 0;
static int search_focus = 0;

/* Animation */
static int vinyl_phase = 0;
static uint64_t last_anim_ms = 0;
static int cursor_on = 1;
static uint64_t last_blink_ms = 0;

/* --- Layout Rects (body 856x636) --- */
static const MuRect R_CLOSE     = {  12,   5,  28, 28 };
static const MuRect R_TAB_0     = {  14,  42, 118, 26 }; /* Hot / Daily */
static const MuRect R_TAB_1     = { 138,  42, 100, 26 }; /* Soaring */
static const MuRect R_TAB_2     = { 244,  42, 126, 26 }; /* Liked / Classics */
static const MuRect R_TAB_3     = { 376,  42,  86, 26 }; /* Lyrics */
static const MuRect R_BTN_QR    = { 694,  42, 148, 26 }; /* QR Login / Logout */

static const MuRect R_DECK      = {  14,  78, 330, 520 };
static const MuRect R_BTN_PREV  = {  28, 520,  58,  36 };
static const MuRect R_BTN_PLAY  = {  94, 516, 110,  44 };
static const MuRect R_BTN_NEXT  = { 212, 520,  58,  36 };
static const MuRect R_BTN_MODE  = { 278, 520,  52,  36 };

static const MuRect R_RIGHT     = { 356,  78, 486, 520 };
static const MuRect R_SEARCH    = { 366,  88, 360,  34 };
static const MuRect R_BTN_FIND  = { 734,  86,  98,  38 };
static const MuRect R_LIST      = { 366, 152, 444, 434 };
static const MuRect R_SB_UP     = { 810, 152,  22,  22 };
static const MuRect R_SB_DN     = { 810, 564,  22,  22 };
static const MuRect R_SB_SHAFT  = { 810, 174,  22, 390 };

static const MuRect R_QR_REF    = { 480, 526, 110,  34 };
static const MuRect R_QR_BACK   = { 606, 526, 110,  34 };

/* --- 1-bit Drawing Primitives --- */
static inline void m_set(int x, int y, uint16_t c) {
    if ((unsigned)x < MU_W && (unsigned)y < MU_H) mu_fb[y * MU_W + x] = c;
}

static void m_fill(int x, int y, int w, int h, uint16_t c) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > MU_W) w = MU_W - x;
    if (y + h > MU_H) h = MU_H - y;
    if (w <= 0 || h <= 0) return;
    for (int j = y; j < y + h; j++) {
        uint16_t *row = mu_fb + j * MU_W + x;
        for (int i = 0; i < w; i++) row[i] = c;
    }
}

static void m_stipple(int x, int y, int w, int h) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > MU_W) w = MU_W - x;
    if (y + h > MU_H) h = MU_H - y;
    if (w <= 0 || h <= 0) return;
    for (int j = y; j < y + h; j++) {
        uint16_t *row = mu_fb + j * MU_W;
        for (int i = x; i < x + w; i++) row[i] = ((i ^ j) & 1) ? BLK : WHT;
    }
}

static void m_dim_stipple(int x, int y, int w, int h) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > MU_W) w = MU_W - x;
    if (y + h > MU_H) h = MU_H - y;
    for (int j = y; j < y + h; j++) {
        uint16_t *row = mu_fb + j * MU_W;
        for (int i = x; i < x + w; i++) if ((i ^ j) & 1) row[i] = WHT;
    }
}

static void m_rect(int x, int y, int w, int h, int t, uint16_t c) {
    m_fill(x, y, w, t, c);
    m_fill(x, y + h - t, w, t, c);
    m_fill(x, y, t, h, c);
    m_fill(x + w - t, y, t, h, c);
}

static void m_rrect(int x, int y, int w, int h, int fill_blk, int border_t) {
    uint16_t bg = fill_blk ? BLK : WHT;
    m_fill(x + 2, y + 2, w - 4, h - 4, bg);
    m_rect(x, y, w, h, border_t, BLK);
    m_fill(x, y, 2, 2, WHT);
    m_fill(x + w - 2, y, 2, 2, WHT);
    m_fill(x, y + h - 2, 2, 2, WHT);
    m_fill(x + w - 2, y + h - 2, 2, 2, WHT);
    m_fill(x + 1, y + 1, 2, 2, BLK);
    m_fill(x + w - 3, y + 1, 2, 2, BLK);
    m_fill(x + 1, y + h - 3, 2, 2, BLK);
    m_fill(x + w - 3, y + h - 3, 2, 2, BLK);
}

static void m_line(int x0, int y0, int x1, int y1, int thick, uint16_t c) {
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        m_fill(x0 - thick / 2, y0 - thick / 2, thick, thick, c);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

static void m_text(int slot, int x, int baseline_y, int max_w, const char *s, uint16_t col) {
    shell_draw_text_1bit_slot(mu_fb, MU_W, MU_H, slot, x, baseline_y, max_w, s, col);
}

static void m_text_center(int slot, int rx, int rw, int baseline_y, const char *s, uint16_t col) {
    int tw = shell_text_width_slot(slot, s);
    int tx = rx + (rw - tw) / 2;
    if (tx < rx + 2) tx = rx + 2;
    m_text(slot, tx, baseline_y, rw - 4, s, col);
}

static uint64_t mu_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

/* 16x16 Classic 1984 Musical Note Icon */
static const uint16_t ICON_NOTE[16] = {
    0x0000, 0x007E, 0x00FE, 0x01C2, 0x0182, 0x0182, 0x0182, 0x0182,
    0x0182, 0x019E, 0x07BE, 0x0F9E, 0x0F8C, 0x0700, 0x0000, 0x0000,
};

static void draw_icon16(int x, int y, const uint16_t rows[16], uint16_t col) {
    for (int r = 0; r < 16; r++)
        for (int c = 0; c < 16; c++)
            if (rows[r] & (0x8000 >> c)) m_set(x + c, y + r, col);
}

/* --- 1984 Spinning 1-bit Vinyl Record + Atkinson Album Cover + Tonearm --- */
static void draw_vinyl_turntable(int cx, int cy, int R) {
    int r2_outer = R * R;
    int r_art = 54;
    int r2_art = r_art * r_art;
    int r2_hole = 7 * 7;

    /* Subtle turntable plinth shadow */
    m_stipple(cx - R - 10, cy - R - 6, R * 2 + 20, R * 2 + 16);
    m_fill(cx - R - 14, cy - R - 10, R * 2 + 20, R * 2 + 16, WHT);
    m_rect(cx - R - 14, cy - R - 10, R * 2 + 20, R * 2 + 16, 2, BLK);

    /* Animated spinning groove glint angles (pure integer fixed-point, zero per-pixel sqrtf!) */
    float ang0 = (float)vinyl_phase * 0.35f;
    int cs0 = (int)(cosf(ang0) * 256.0f);
    int sn0 = (int)(sinf(ang0) * 256.0f);
    int r2_b1 = (r_art + 1) * (r_art + 1);
    int r2_b2 = (r_art + 2) * (r_art + 2);

    for (int dy = -R; dy <= R; dy++) {
        int dy2 = dy * dy;
        for (int dx = -R; dx <= R; dx++) {
            int d2 = dx * dx + dy2;
            if (d2 > r2_outer) continue;
            if (d2 <= r2_hole) {
                m_set(cx + dx, cy + dy, WHT);
                continue;
            }
            if (d2 <= r2_art) {
                /* Center circular 1-bit Atkinson Album Art (or classic striped label) */
                if (cover_valid) {
                    int sx = 80 + (dx * 78) / r_art;
                    int sy = 80 + (dy * 78) / r_art;
                    if (sx >= 0 && sx < 160 && sy >= 0 && sy < 160) {
                        int blk = (cover_bits[sy * 20 + (sx >> 3)] & (0x80 >> (sx & 7))) != 0;
                        m_set(cx + dx, cy + dy, blk ? BLK : WHT);
                    }
                } else {
                    int ring = ((d2 >> 8) & 1);
                    m_set(cx + dx, cy + dy, (ring && ((dx ^ dy) & 1)) ? BLK : WHT);
                }
                continue;
            }
            /* Outer black vinyl record with rotating specular groove highlights (zero sqrtf!) */
            int border = (d2 >= r2_b1 && d2 <= r2_b2);
            int ring_g = ((d2 >= 3782 && d2 <= 3906) || (d2 >= 4830 && d2 <= 4970) || (d2 >= 6006 && d2 <= 6162));
            int glint = 0;
            if (ring_g) {
                int rx = dx * cs0 - dy * sn0;
                int ry = dx * sn0 + dy * cs0;
                if (rx < 0) rx = -rx;
                if (ry < 0) ry = -ry;
                glint = (rx * 10 > ry * 14);
            }
            m_set(cx + dx, cy + dy, (glint || border) ? WHT : BLK);
        }
    }

    /* Classic 1984 Turntable Tonearm (top-right pivot, swings onto vinyl when playing) */
    int px = cx + R - 4, py = cy - R + 2;
    m_fill(px - 7, py - 7, 15, 15, WHT);
    m_rect(px - 7, py - 7, 15, 15, 2, BLK);
    m_fill(px - 2, py - 2, 5, 5, BLK);

    int active = (is_playing && !is_paused);
    int tx = active ? (cx + 48) : (cx + R - 2);
    int ty = active ? (cy + 36) : (cy + 46);
    m_line(px, py, tx, ty, 5, WHT);
    m_line(px, py, tx, ty, 3, BLK);
    /* Cartridge headshell */
    m_fill(tx - 5, ty - 3, 10, 12, BLK);
    m_fill(tx - 3, ty - 1, 6, 8, WHT);
    m_fill(tx - 1, ty + 1, 2, 4, BLK);
}

static void fmt_mmss(int sec, char *out, size_t sz) {
    if (sec < 0) sec = 0;
    snprintf(out, sz, "%02d:%02d", sec / 60, sec % 60);
}

static void draw_music_search_box(void) {
    m_fill(R_SEARCH.x, R_SEARCH.y, R_SEARCH.w, R_SEARCH.h, WHT);
    m_rect(R_SEARCH.x, R_SEARCH.y, R_SEARCH.w, R_SEARCH.h, search_focus ? 2 : 1, BLK);
    m_text(SF_BOLD_15, R_SEARCH.x + 8, R_SEARCH.y + 23, 18, ">", BLK);
    if (search_len == 0) {
        m_text(SF_REG_13, R_SEARCH.x + 26, R_SEARCH.y + 22, R_SEARCH.w - 34,
               "Type to search songs/artists (English/Pinyin)...", BLK);
        m_dim_stipple(R_SEARCH.x + 24, R_SEARCH.y + 4, R_SEARCH.w - 28, R_SEARCH.h - 8);
        if (search_focus && cursor_on) m_fill(R_SEARCH.x + 24, R_SEARCH.y + 8, 2, 18, BLK);
    } else {
        m_text(SF_MONO_15, R_SEARCH.x + 24, R_SEARCH.y + 23, R_SEARCH.w - 32, search_buf, BLK);
        if (cursor_on) {
            int cx = R_SEARCH.x + 24 + shell_text_width_slot(SF_MONO_15, search_buf) + 2;
            if (cx < R_SEARCH.x + R_SEARCH.w - 8) m_fill(cx, R_SEARCH.y + 8, 7, 18, BLK);
        }
    }
}

static void draw_music_tracklist(void) {
    /* Tracklist Frame & Scrollbar */
    m_fill(R_LIST.x, R_LIST.y, R_LIST.w, R_LIST.h, WHT);
    m_rect(R_LIST.x, R_LIST.y, R_LIST.w, R_LIST.h, 2, BLK);

    m_stipple(R_SB_SHAFT.x, R_SB_SHAFT.y, R_SB_SHAFT.w, R_SB_SHAFT.h);
    m_rect(R_SB_UP.x, R_SB_UP.y, R_SB_UP.w, R_LIST.h, 2, BLK);
    m_fill(R_SB_UP.x + 2, R_SB_UP.y + 2, R_SB_UP.w - 4, R_SB_UP.h - 4, WHT);
    m_fill(R_SB_UP.x, R_SB_UP.y + R_SB_UP.h - 2, R_SB_UP.w, 2, BLK);
    for (int k = 0; k < 5; k++) m_fill(R_SB_UP.x + 11 - k, R_SB_UP.y + 8 + k, k * 2 + 1, 1, BLK);
    m_fill(R_SB_DN.x + 2, R_SB_DN.y + 2, R_SB_DN.w - 4, R_SB_DN.h - 4, WHT);
    m_fill(R_SB_DN.x, R_SB_DN.y, R_SB_DN.w, 2, BLK);
    for (int k = 0; k < 5; k++) m_fill(R_SB_DN.x + 11 - k, R_SB_DN.y + 13 - k, k * 2 + 1, 1, BLK);

    if (num_tracks > VIS_ROWS) {
        int track_h = R_SB_SHAFT.h - 4;
        int thumb_h = (VIS_ROWS * track_h) / num_tracks;
        if (thumb_h < 24) thumb_h = 24;
        int max_top = num_tracks - VIS_ROWS;
        int ty = R_SB_SHAFT.y + 2 + (list_top * (track_h - thumb_h)) / (max_top > 0 ? max_top : 1);
        m_fill(R_SB_SHAFT.x + 2, ty, R_SB_SHAFT.w - 4, thumb_h, WHT);
        m_rect(R_SB_SHAFT.x + 2, ty, R_SB_SHAFT.w - 4, thumb_h, 2, BLK);
    }

    if (num_tracks == 0) {
        m_text_center(SF_REG_15, R_LIST.x, R_LIST.w, R_LIST.y + 210, "Loading tracks...", BLK);
    } else {
        int row_h = 38;
        for (int r = 0; r < VIS_ROWS && (list_top + r) < num_tracks; r++) {
            int idx = list_top + r;
            TrackItem *t = &tracks[idx];
            int ry = R_LIST.y + 6 + r * row_h;
            int sel = (idx == sel_idx);
            if (sel) m_fill(R_LIST.x + 4, ry, R_LIST.w - 8, row_h - 2, BLK);
            else if (r > 0) m_stipple(R_LIST.x + 8, ry - 1, R_LIST.w - 16, 1);

            uint16_t fg = sel ? WHT : BLK;
            char num_s[16];
            if (idx == play_idx && is_playing) snprintf(num_s, sizeof(num_s), ">>");
            else snprintf(num_s, sizeof(num_s), "%02d", idx + 1);
            m_text(SF_MONO_13, R_LIST.x + 10, ry + 23, 28, num_s, fg);

            m_text(SF_BOLD_13, R_LIST.x + 38, ry + 17, R_LIST.w - 114, t->name, fg);
            m_text(SF_REG_13,  R_LIST.x + 38, ry + 33, R_LIST.w - 114, t->artist, fg);

            char dstr[16];
            fmt_mmss(t->dur, dstr, sizeof(dstr));
            m_text(SF_MONO_13, R_LIST.x + R_LIST.w - 54, ry + 23, 48, dstr, fg);
            if (t->vip) {
                int vx = R_LIST.x + R_LIST.w - 86;
                m_rect(vx, ry + 10, 28, 16, 1, fg);
                m_text_center(SF_REG_13, vx, 28, ry + 22, "V", fg);
            }
        }
    }
}

/* --- Main 1984 1-bit Music Renderer --- */
static void music_draw(void) {
    if (!mu_open || !mu_dpy || !mu_win || !mu_fb) return;

    m_stipple(0, 0, MU_W, MU_H);
    m_fill(4, 4, MU_W - 4, MU_H - 4, BLK);
    int bw = MU_W - 4, bh = MU_H - 4;
    m_fill(0, 0, bw, bh, WHT);
    m_rect(0, 0, bw, bh, 2, BLK);

    /* === 1984 Pinstripe Title Bar === */
    m_fill(0, 35, bw, 2, BLK);
    for (int py = 6; py <= 28; py += 4) m_fill(6, py, bw - 12, 2, BLK);
    /* Close Box */
    m_fill(14, 7, 22, 22, WHT);
    m_rect(16, 9, 18, 18, 2, BLK);

    const char *title = (is_playing && !is_paused)
        ? "NetEase Cloud 1984  [Playing]"
        : "NetEase Cloud 1984";
    int tw = shell_text_width_slot(SF_BOLD_18, title);
    int box_w = tw + 46;
    int bx = (bw - box_w) / 2;
    m_fill(bx, 4, box_w, 29, WHT);
    draw_icon16(bx + 10, 10, ICON_NOTE, BLK);
    m_text(SF_BOLD_18, bx + 32, 25, tw + 8, title, BLK);

    /* === Top Tabs & QR Login Button === */
    m_fill(2, 72, bw - 4, 1, BLK);
    const char *t0 = mu_logged_in ? "Daily" : "Hot Chart";
    const char *t2 = mu_logged_in ? "My Liked" : "Classics";
    m_rrect(R_TAB_0.x, R_TAB_0.y, R_TAB_0.w, R_TAB_0.h, cur_tab == 0, 1);
    m_text_center(SF_BOLD_13, R_TAB_0.x, R_TAB_0.w, R_TAB_0.y + 18, t0, cur_tab == 0 ? WHT : BLK);

    m_rrect(R_TAB_1.x, R_TAB_1.y, R_TAB_1.w, R_TAB_1.h, cur_tab == 1, 1);
    m_text_center(SF_BOLD_13, R_TAB_1.x, R_TAB_1.w, R_TAB_1.y + 18, "Soaring", cur_tab == 1 ? WHT : BLK);

    m_rrect(R_TAB_2.x, R_TAB_2.y, R_TAB_2.w, R_TAB_2.h, cur_tab == 2, 1);
    m_text_center(SF_BOLD_13, R_TAB_2.x, R_TAB_2.w, R_TAB_2.y + 18, t2, cur_tab == 2 ? WHT : BLK);

    m_rrect(R_TAB_3.x, R_TAB_3.y, R_TAB_3.w, R_TAB_3.h, cur_tab == 3, 1);
    m_text_center(SF_BOLD_13, R_TAB_3.x, R_TAB_3.w, R_TAB_3.y + 18, "Lyrics", cur_tab == 3 ? WHT : BLK);

    if (mu_logged_in) {
        char ub[80];
        snprintf(ub, sizeof(ub), "%s [Out]", mu_user[0] ? mu_user : "Signed In");
        m_rrect(R_BTN_QR.x, R_BTN_QR.y, R_BTN_QR.w, R_BTN_QR.h, 0, 1);
        m_text_center(SF_BOLD_13, R_BTN_QR.x, R_BTN_QR.w, R_BTN_QR.y + 18, ub, BLK);
    } else {
        m_rrect(R_BTN_QR.x, R_BTN_QR.y, R_BTN_QR.w, R_BTN_QR.h, cur_tab == 4, 2);
        m_text_center(SF_BOLD_13, R_BTN_QR.x, R_BTN_QR.w, R_BTN_QR.y + 18, "QR Login", cur_tab == 4 ? WHT : BLK);
    }

    /* === Left Turntable Deck === */
    m_fill(R_DECK.x, R_DECK.y, R_DECK.w, R_DECK.h, WHT);
    m_rect(R_DECK.x, R_DECK.y, R_DECK.w, R_DECK.h, 2, BLK);

    draw_vinyl_turntable(R_DECK.x + R_DECK.w / 2, R_DECK.y + 114, 86);

    /* Track Name + Artist */
    m_text_center(SF_BOLD_15, R_DECK.x + 8, R_DECK.w - 16, R_DECK.y + 236, now_name, BLK);
    m_text_center(SF_REG_13,  R_DECK.x + 8, R_DECK.w - 16, R_DECK.y + 258, now_artist, BLK);

    /* Synced 2-line Lyric Box */
    int lx = R_DECK.x + 12, ly = R_DECK.y + 274, lw = R_DECK.w - 24, lh = 66;
    m_rect(lx, ly, lw, lh, 1, BLK);
    if (cur_lrc[0]) {
        m_fill(lx + 4, ly + 6, lw - 8, 24, BLK);
        m_text_center(SF_BOLD_13, lx + 6, lw - 12, ly + 23, cur_lrc, WHT);
        if (next_lrc[0]) {
            m_text_center(SF_REG_13, lx + 6, lw - 12, ly + 52, next_lrc, BLK);
        }
    } else {
        m_text_center(SF_REG_13, lx + 6, lw - 12, ly + 38,
                      is_playing ? "(Instrumental / No synced lyrics)" : "1984 1-Bit Turntable Ready", BLK);
    }

    /* Progress Bar */
    int px0 = R_DECK.x + 16, py0 = R_DECK.y + 364, pw0 = R_DECK.w - 32;
    char t_cur[16], t_dur[16];
    fmt_mmss(cur_sec, t_cur, sizeof(t_cur));
    fmt_mmss(dur_sec, t_dur, sizeof(t_dur));
    m_text(SF_MONO_13, px0, py0 - 6, 80, t_cur, BLK);
    int dw = shell_text_width_slot(SF_MONO_13, t_dur);
    m_text(SF_MONO_13, px0 + pw0 - dw, py0 - 6, 80, t_dur, BLK);

    m_fill(px0, py0, pw0, 12, WHT);
    m_rect(px0, py0, pw0, 12, 2, BLK);
    if (dur_sec > 0 && cur_sec > 0) {
        int fw = (cur_sec * (pw0 - 4)) / dur_sec;
        if (fw > pw0 - 4) fw = pw0 - 4;
        if (fw > 0) m_fill(px0 + 2, py0 + 2, fw, 8, BLK);
    }

    /* Transport Buttons */
    m_rrect(R_BTN_PREV.x, R_BTN_PREV.y, R_BTN_PREV.w, R_BTN_PREV.h, 0, 2);
    m_text_center(SF_BOLD_15, R_BTN_PREV.x, R_BTN_PREV.w, R_BTN_PREV.y + 24, "|<", BLK);

    /* Classic Double-Ring Default Play/Pause Button */
    m_rrect(R_BTN_PLAY.x, R_BTN_PLAY.y, R_BTN_PLAY.w, R_BTN_PLAY.h, 0, 3);
    m_rrect(R_BTN_PLAY.x + 4, R_BTN_PLAY.y + 4, R_BTN_PLAY.w - 8, R_BTN_PLAY.h - 8, 0, 1);
    m_text_center(SF_BOLD_15, R_BTN_PLAY.x + 4, R_BTN_PLAY.w - 8, R_BTN_PLAY.y + 28,
                  (is_playing && !is_paused) ? "Pause" : "Play", BLK);

    m_rrect(R_BTN_NEXT.x, R_BTN_NEXT.y, R_BTN_NEXT.w, R_BTN_NEXT.h, 0, 2);
    m_text_center(SF_BOLD_15, R_BTN_NEXT.x, R_BTN_NEXT.w, R_BTN_NEXT.y + 24, ">|", BLK);

    static const char *MODE_TXT[3] = { "Seq", "Shf", "1x" };
    m_rrect(R_BTN_MODE.x, R_BTN_MODE.y, R_BTN_MODE.w, R_BTN_MODE.h, 0, 1);
    m_text_center(SF_BOLD_13, R_BTN_MODE.x, R_BTN_MODE.w, R_BTN_MODE.y + 23, MODE_TXT[play_mode % 3], BLK);

    /* Status line inside Deck */
    m_fill(R_DECK.x + 8, R_DECK.y + R_DECK.h - 32, R_DECK.w - 16, 1, BLK);
    m_text_center(SF_REG_13, R_DECK.x + 8, R_DECK.w - 16, R_DECK.y + R_DECK.h - 11, status_msg, BLK);

    /* === Right Pane === */
    m_fill(R_RIGHT.x, R_RIGHT.y, R_RIGHT.w, R_RIGHT.h, WHT);
    m_rect(R_RIGHT.x, R_RIGHT.y, R_RIGHT.w, R_RIGHT.h, 2, BLK);

    if (cur_tab == 4) {
        /* 1984 Classic 1-bit QR Code Login Panel */
        m_text_center(SF_BOLD_18, R_RIGHT.x, R_RIGHT.w, R_RIGHT.y + 42, "NetEase Cloud QR Login", BLK);
        m_text_center(SF_REG_13,  R_RIGHT.x + 20, R_RIGHT.w - 40, R_RIGHT.y + 68,
                      "Unlocks Daily Recommend, Liked Songs & VIP tracks.", BLK);
        m_text_center(SF_REG_13,  R_RIGHT.x + 20, R_RIGHT.w - 40, R_RIGHT.y + 88,
                      "Cookie stored locally only (/opt/mac/ncm.cookie, 600).", BLK);

        int qbox = 240;
        int qx = R_RIGHT.x + (R_RIGHT.w - qbox) / 2;
        int qy = R_RIGHT.y + 112;
        m_fill(qx + 4, qy + 4, qbox, qbox, BLK);
        m_fill(qx, qy, qbox, qbox, WHT);
        m_rect(qx, qy, qbox, qbox, 2, BLK);

        if (qr_size > 0) {
            int cell = (qbox - 24) / qr_size;
            if (cell < 2) cell = 2;
            int total = cell * qr_size;
            int ox = qx + (qbox - total) / 2;
            int oy = qy + (qbox - total) / 2;
            for (int r = 0; r < qr_size; r++) {
                for (int c = 0; c < qr_size; c++) {
                    if (qr_bits[r * qr_size + c] == '1') {
                        m_fill(ox + c * cell, oy + r * cell, cell, cell, BLK);
                    }
                }
            }
        } else {
            m_text_center(SF_BOLD_15, qx, qbox, qy + 124, "Generating QR...", BLK);
        }

        m_text_center(SF_BOLD_13, R_RIGHT.x + 16, R_RIGHT.w - 32, qy + qbox + 34, qr_status, BLK);

        m_rrect(R_QR_REF.x, R_QR_REF.y, R_QR_REF.w, R_QR_REF.h, 0, 2);
        m_text_center(SF_BOLD_13, R_QR_REF.x, R_QR_REF.w, R_QR_REF.y + 22, "Refresh QR", BLK);
        m_rrect(R_QR_BACK.x, R_QR_BACK.y, R_QR_BACK.w, R_QR_BACK.h, 0, 1);
        m_text_center(SF_BOLD_13, R_QR_BACK.x, R_QR_BACK.w, R_QR_BACK.y + 22, "Back", BLK);
    } else if (cur_tab == 3) {
        /* Full Synced Lyrics Panel */
        m_fill(R_RIGHT.x + 2, R_RIGHT.y + 38, R_RIGHT.w - 4, 1, BLK);
        m_text_center(SF_BOLD_15, R_RIGHT.x + 10, R_RIGHT.w - 20, R_RIGHT.y + 26,
                      "Synced LRC Lyrics", BLK);
        if (num_lrc_lines == 0) {
            m_text_center(SF_REG_15, R_RIGHT.x + 20, R_RIGHT.w - 40, R_RIGHT.y + 250,
                          "Play a song to view synced lyrics.", BLK);
        } else {
            int center = (cur_lrc_idx >= 0) ? cur_lrc_idx : 0;
            int start = center - 5;
            if (start < 0) start = 0;
            int y = R_RIGHT.y + 72;
            for (int i = start; i < num_lrc_lines && y < R_RIGHT.y + R_RIGHT.h - 18; i++) {
                if (i == cur_lrc_idx) {
                    m_fill(R_RIGHT.x + 16, y - 20, R_RIGHT.w - 32, 28, BLK);
                    m_text_center(SF_BOLD_15, R_RIGHT.x + 22, R_RIGHT.w - 44, y, lrc_lines[i], WHT);
                } else {
                    m_text_center(SF_REG_15, R_RIGHT.x + 22, R_RIGHT.w - 44, y, lrc_lines[i], BLK);
                }
                y += 32;
            }
        }
    } else {
        /* Search Bar + Tracklist */
        draw_music_search_box();

        m_rrect(R_BTN_FIND.x, R_BTN_FIND.y, R_BTN_FIND.w, R_BTN_FIND.h, 0, 2);
        m_text_center(SF_BOLD_13, R_BTN_FIND.x, R_BTN_FIND.w, R_BTN_FIND.y + 24, "Search", BLK);

        /* List Header */
        char hdr[128];
        snprintf(hdr, sizeof(hdr), "%s (%d)", list_title, num_tracks);
        m_text(SF_BOLD_13, R_LIST.x + 2, R_LIST.y - 8, R_LIST.w - 4, hdr, BLK);

        draw_music_tracklist();
    }

    /* === Footer === */
    m_fill(2, bh - 26, bw - 4, 1, BLK);
    m_text_center(SF_REG_13, 4, bw - 8, bh - 8,
                  "[Type] Search  [Return] Play  [Space] Pause  [Left/Right] Prev/Next  [Tab] Lyrics  [Esc] Background Play", BLK);

    xo_shm_put(&mu_surf, mu_dpy, mu_win, mu_gc, 0, 0, MU_W, MU_H);
    XFlush(mu_dpy);
}

/* Fast MIT-SHM partial redraw helpers (~1ms instead of ~35ms+!) */
static void music_draw_search_only(void) {
    if (!mu_open || !mu_dpy || !mu_win || !mu_fb || cur_tab == 3 || cur_tab == 4) return;
    draw_music_search_box();
    xo_shm_put(&mu_surf, mu_dpy, mu_win, mu_gc, R_SEARCH.x, R_SEARCH.y, R_SEARCH.w, R_SEARCH.h);
    XFlush(mu_dpy);
}

static void music_draw_list_only(void) {
    if (!mu_open || !mu_dpy || !mu_win || !mu_fb || cur_tab == 3 || cur_tab == 4) return;
    draw_music_tracklist();
    xo_shm_put(&mu_surf, mu_dpy, mu_win, mu_gc, R_LIST.x, R_LIST.y, (R_SB_UP.x + R_SB_UP.w) - R_LIST.x, R_LIST.h);
    XFlush(mu_dpy);
}

static void music_draw_vinyl_only(void) {
    if (!mu_open || !mu_dpy || !mu_win || !mu_fb) return;
    int cx = R_DECK.x + R_DECK.w / 2, cy = R_DECK.y + 114, R = 86;
    int rx = cx - R - 14, ry = cy - R - 10, rw = R * 2 + 28, rh = R * 2 + 24;
    m_fill(rx, ry, rw, rh, WHT);
    draw_vinyl_turntable(cx, cy, R);
    xo_shm_put(&mu_surf, mu_dpy, mu_win, mu_gc, rx, ry, rw, rh);
    XFlush(mu_dpy);
}

static void music_draw_prog_only(void) {
    if (!mu_open || !mu_dpy || !mu_win || !mu_fb) return;
    int bx = R_DECK.x + 10, by = R_DECK.y + 272, bw = R_DECK.w - 20, bh = 110;
    m_fill(bx, by, bw, bh, WHT);

    int lx = R_DECK.x + 12, ly = R_DECK.y + 274, lw = R_DECK.w - 24, lh = 66;
    m_rect(lx, ly, lw, lh, 1, BLK);
    if (cur_lrc[0]) {
        m_fill(lx + 4, ly + 6, lw - 8, 24, BLK);
        m_text_center(SF_BOLD_13, lx + 6, lw - 12, ly + 23, cur_lrc, WHT);
        if (next_lrc[0]) m_text_center(SF_REG_13, lx + 6, lw - 12, ly + 52, next_lrc, BLK);
    } else {
        m_text_center(SF_REG_13, lx + 6, lw - 12, ly + 38,
                      is_playing ? "(Instrumental / No synced lyrics)" : "1984 1-Bit Turntable Ready", BLK);
    }

    int px0 = R_DECK.x + 16, py0 = R_DECK.y + 364, pw0 = R_DECK.w - 32;
    char t_cur[16], t_dur[16];
    fmt_mmss(cur_sec, t_cur, sizeof(t_cur));
    fmt_mmss(dur_sec, t_dur, sizeof(t_dur));
    m_text(SF_MONO_13, px0, py0 - 6, 80, t_cur, BLK);
    int dw = shell_text_width_slot(SF_MONO_13, t_dur);
    m_text(SF_MONO_13, px0 + pw0 - dw, py0 - 6, 80, t_dur, BLK);

    m_fill(px0, py0, pw0, 12, WHT);
    m_rect(px0, py0, pw0, 12, 2, BLK);
    if (dur_sec > 0 && cur_sec > 0) {
        int fw = (cur_sec * (pw0 - 4)) / dur_sec;
        if (fw > pw0 - 4) fw = pw0 - 4;
        if (fw > 0) m_fill(px0 + 2, py0 + 2, fw, 8, BLK);
    }

    xo_shm_put(&mu_surf, mu_dpy, mu_win, mu_gc, bx, by, bw, bh);
    XFlush(mu_dpy);
}

/* --- JSON Helpers --- */
static void json_esc(const char *in, char *out, size_t out_sz) {
    size_t o = 0;
    for (const char *p = in; *p && o + 6 < out_sz; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '"')       { out[o++] = '\\'; out[o++] = '"'; }
        else if (c == '\\') { out[o++] = '\\'; out[o++] = '\\'; }
        else if (c == '\n') { out[o++] = '\\'; out[o++] = 'n'; }
        else if (c >= 0x20) { out[o++] = (char)c; }
    }
    out[o] = '\0';
}

static const char *j_find(const char *json, const char *key) {
    size_t klen = strlen(key);
    const char *p = json;
    while (*p) {
        if (*p != '"') { p++; continue; }
        const char *ks = p + 1;
        p++;
        while (*p && *p != '"') { if (*p == '\\' && p[1]) p += 2; else p++; }
        if (*p != '"') return NULL;
        size_t len = (size_t)(p - ks);
        p++;
        const char *q = p;
        while (*q == ' ' || *q == '\t') q++;
        if (*q == ':' && len == klen && memcmp(ks, key, klen) == 0) {
            q++;
            while (*q == ' ' || *q == '\t') q++;
            return q;
        }
    }
    return NULL;
}

static int j_str(const char *json, const char *key, char *out, size_t out_sz) {
    const char *p = j_find(json, key);
    if (!p || *p != '"') return 0;
    p++;
    size_t o = 0;
    while (*p && *p != '"' && o + 1 < out_sz) {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'n') out[o++] = ' ';
            else if (*p == 't') out[o++] = ' ';
            else out[o++] = *p;
            p++;
        } else {
            out[o++] = *p++;
        }
    }
    out[o] = '\0';
    return 1;
}

static int j_int(const char *json, const char *key, int fb) {
    const char *p = j_find(json, key);
    if (!p) return fb;
    if (*p == '-' || isdigit((unsigned char)*p)) return atoi(p);
    return fb;
}

static int j_bool(const char *json, const char *key, int fb) {
    const char *p = j_find(json, key);
    if (!p) return fb;
    if (strncmp(p, "true", 4) == 0) return 1;
    if (strncmp(p, "false", 5) == 0) return 0;
    return fb;
}

/* --- Backend Process Control --- */
static void ncm_send(const char *line) {
    if (ncm_in_fd < 0) return;
    ssize_t w = write(ncm_in_fd, line, strlen(line));
    (void)w;
}

static void ncm_ensure_started(void) {
    if (ncm_pid > 0 && ncm_in_fd >= 0 && ncm_out_fd >= 0) return;
    int in_p[2], out_p[2];
    if (pipe(in_p) != 0) return;
    if (pipe(out_p) != 0) { close(in_p[0]); close(in_p[1]); return; }
    pid_t p = fork();
    if (p == 0) {
        dup2(in_p[0], 0);
        dup2(out_p[1], 1);
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) { dup2(dn, 2); close(dn); }
        close(in_p[0]); close(in_p[1]);
        close(out_p[0]); close(out_p[1]);
        execl("/usr/bin/python3", "python3", "-u", "/opt/mac/ncm-backend.py", (char *)NULL);
        _exit(127);
    }
    close(in_p[0]);
    close(out_p[1]);
    if (p > 0) {
        ncm_pid = p;
        ncm_in_fd = in_p[1];
        ncm_out_fd = out_p[0];
        fcntl(ncm_out_fd, F_SETFL, O_NONBLOCK);
        ncm_rx_len = 0;
    } else {
        close(in_p[1]);
        close(out_p[0]);
    }
}

static void parse_tracks_array(const char *line) {
    const char *arr = j_find(line, "items");
    if (!arr || *arr != '[') return;
    num_tracks = 0;
    const char *p = arr + 1;
    while (*p && num_tracks < MAX_TRACKS) {
        while (*p && *p != '{' && *p != ']') p++;
        if (*p != '{') break;
        const char *obj_s = p;
        int depth = 0, in_s = 0;
        while (*p) {
            if (*p == '\\' && in_s && p[1]) { p += 2; continue; }
            if (*p == '"') in_s = !in_s;
            else if (!in_s) {
                if (*p == '{') depth++;
                else if (*p == '}') { depth--; if (depth == 0) { p++; break; } }
            }
            p++;
        }
        size_t olen = (size_t)(p - obj_s);
        if (olen >= 512) olen = 511;
        char obj[512];
        memcpy(obj, obj_s, olen);
        obj[olen] = '\0';
        TrackItem *t = &tracks[num_tracks++];
        memset(t, 0, sizeof(*t));
        t->id = j_int(obj, "id", 0);
        t->dur = j_int(obj, "dur", 0);
        t->vip = j_bool(obj, "vip", 0);
        j_str(obj, "name", t->name, sizeof(t->name));
        j_str(obj, "artist", t->artist, sizeof(t->artist));
    }
    sel_idx = 0;
    list_top = 0;
}

static void parse_lyrics_array(const char *line) {
    const char *arr = j_find(line, "lines");
    if (!arr || *arr != '[') return;
    num_lrc_lines = 0;
    const char *p = arr + 1;
    while (*p && num_lrc_lines < MAX_LRC) {
        while (*p && *p != '"' && *p != ']') p++;
        if (*p != '"') break;
        p++;
        char *dst = lrc_lines[num_lrc_lines++];
        size_t o = 0;
        while (*p && *p != '"' && o + 1 < sizeof(lrc_lines[0])) {
            if (*p == '\\' && p[1]) { p++; dst[o++] = (*p == 'n') ? ' ' : *p; p++; }
            else dst[o++] = *p++;
        }
        dst[o] = '\0';
        if (*p == '"') p++;
    }
}

static void handle_ncm_line(const char *line) {
    char ev[32] = "";
    if (!j_str(line, "ev", ev, sizeof(ev))) return;

    if (strcmp(ev, "ready") == 0) {
        mu_logged_in = j_bool(line, "logged_in", 0);
        j_str(line, "user", mu_user, sizeof(mu_user));
        if (mu_open) music_draw();
    } else if (strcmp(ev, "tracks") == 0) {
        j_str(line, "title", list_title, sizeof(list_title));
        parse_tracks_array(line);
        snprintf(status_msg, sizeof(status_msg), "Loaded %d tracks", num_tracks);
        if (mu_open) music_draw();
    } else if (strcmp(ev, "now") == 0) {
        play_idx = j_int(line, "idx", -1);
        j_str(line, "name", now_name, sizeof(now_name));
        j_str(line, "artist", now_artist, sizeof(now_artist));
        dur_sec = j_int(line, "dur", 0);
        cur_sec = 0;
        cur_lrc[0] = '\0';
        next_lrc[0] = '\0';
        num_lrc_lines = 0;
        cur_lrc_idx = -1;
        cover_valid = 0;
        j_str(line, "status", status_msg, sizeof(status_msg));
        if (mu_open) music_draw();
    } else if (strcmp(ev, "cover") == 0) {
        char path[128] = "";
        if (j_str(line, "path", path, sizeof(path))) {
            FILE *f = fopen(path, "rb");
            if (f) {
                if (fread(cover_bits, 1, sizeof(cover_bits), f) == sizeof(cover_bits))
                    cover_valid = 1;
                fclose(f);
            }
            if (mu_open) music_draw();
        }
    } else if (strcmp(ev, "lyrics") == 0) {
        parse_lyrics_array(line);
        if (mu_open) music_draw();
    } else if (strcmp(ev, "prog") == 0) {
        int prev_lidx = cur_lrc_idx;
        int prev_pl = is_playing, prev_pa = is_paused;
        cur_sec = j_int(line, "cur", cur_sec);
        int d = j_int(line, "dur", dur_sec);
        if (d > 0) dur_sec = d;
        is_playing = j_bool(line, "playing", is_playing);
        is_paused = j_bool(line, "paused", is_paused);
        cur_lrc_idx = j_int(line, "lidx", cur_lrc_idx);
        j_str(line, "lrc", cur_lrc, sizeof(cur_lrc));
        j_str(line, "lrc_next", next_lrc, sizeof(next_lrc));
        if (mu_open) {
            if (prev_pl != is_playing || prev_pa != is_paused || (cur_tab == 3 && prev_lidx != cur_lrc_idx))
                music_draw();
            else
                music_draw_prog_only();
        }
    } else if (strcmp(ev, "state") == 0) {
        is_playing = j_bool(line, "playing", is_playing);
        is_paused = j_bool(line, "paused", is_paused);
        j_str(line, "status", status_msg, sizeof(status_msg));
        if (mu_open) music_draw();
    } else if (strcmp(ev, "mode") == 0) {
        play_mode = j_int(line, "mode", 0) % 3;
        if (mu_open) music_draw();
    } else if (strcmp(ev, "status") == 0 || strcmp(ev, "error") == 0) {
        j_str(line, "msg", status_msg, sizeof(status_msg));
        if (mu_open) music_draw();
    } else if (strcmp(ev, "qr") == 0) {
        qr_size = j_int(line, "size", 0);
        j_str(line, "bits", qr_bits, sizeof(qr_bits));
        j_str(line, "status", qr_status, sizeof(qr_status));
        if (mu_open) music_draw();
    } else if (strcmp(ev, "qr_status") == 0) {
        j_str(line, "status", qr_status, sizeof(qr_status));
        if (mu_open) music_draw();
    } else if (strcmp(ev, "qr_err") == 0) {
        j_str(line, "msg", qr_status, sizeof(qr_status));
        if (mu_open) music_draw();
    } else if (strcmp(ev, "qr_done") == 0) {
        mu_logged_in = 1;
        j_str(line, "user", mu_user, sizeof(mu_user));
        cur_tab = 0;
        snprintf(status_msg, sizeof(status_msg), "Welcome, %s!", mu_user);
        if (mu_open) music_draw();
    }
}

static void poll_ncm(void) {
    if (ncm_out_fd < 0) return;
    char tmp[2048];
    ssize_t n;
    while ((n = read(ncm_out_fd, tmp, sizeof(tmp))) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            if (tmp[i] == '\n') {
                ncm_rx[ncm_rx_len] = '\0';
                if (ncm_rx_len > 0) handle_ncm_line(ncm_rx);
                ncm_rx_len = 0;
            } else if (ncm_rx_len + 1 < (int)sizeof(ncm_rx)) {
                ncm_rx[ncm_rx_len++] = tmp[i];
            }
        }
    }
    if (n == 0) {
        close(ncm_out_fd);
        ncm_out_fd = -1;
        if (ncm_pid > 0) { waitpid(ncm_pid, NULL, WNOHANG); ncm_pid = -1; }
    }
}

/* --- Keycode -> Printable ASCII --- */
static char mu_key_to_ascii(int code, int shift) {
    static const char n1[] = "1234567890-=";
    static const char s1[] = "!@#$%^&*()_+";
    static const char n2[] = "qwertyuiop[]";
    static const char s2[] = "QWERTYUIOP{}";
    static const char n3[] = "asdfghjkl;'`";
    static const char s3[] = "ASDFGHJKL:\"~";
    static const char n4[] = "zxcvbnm,./";
    static const char s4[] = "ZXCVBNM<>?";
    if (code >= KEY_1 && code <= KEY_EQUAL) return shift ? s1[code - KEY_1] : n1[code - KEY_1];
    if (code >= KEY_Q && code <= KEY_RIGHTBRACE) return shift ? s2[code - KEY_Q] : n2[code - KEY_Q];
    if (code >= KEY_A && code <= KEY_GRAVE) return shift ? s3[code - KEY_A] : n3[code - KEY_A];
    if (code == KEY_BACKSLASH) return shift ? '|' : '\\';
    if (code >= KEY_Z && code <= KEY_SLASH) return shift ? s4[code - KEY_Z] : n4[code - KEY_Z];
    if (code == KEY_SPACE) return ' ';
    return 0;
}

static void trigger_search(void) {
    if (search_len <= 0) return;
    ncm_ensure_started();
    char esc[256], cmd[320];
    json_esc(search_buf, esc, sizeof(esc));
    snprintf(cmd, sizeof(cmd), "{\"cmd\":\"search\",\"q\":\"%s\"}\n", esc);
    ncm_send(cmd);
    cur_tab = 0;
    search_focus = 0;
    music_draw();
}

static void play_selected(void) {
    if (num_tracks <= 0 || sel_idx < 0 || sel_idx >= num_tracks) return;
    ncm_ensure_started();
    char cmd[64];
    snprintf(cmd, sizeof(cmd), "{\"cmd\":\"play_idx\",\"idx\":%d}\n", sel_idx);
    ncm_send(cmd);
}

static void switch_tab(int t) {
    if (cur_tab == 4 && t != 4) ncm_send("{\"cmd\":\"qr_cancel\"}\n");
    cur_tab = t;
    search_focus = 0;
    ncm_ensure_started();
    if (t == 0) ncm_send(mu_logged_in ? "{\"cmd\":\"tab\",\"tab\":\"daily\"}\n" : "{\"cmd\":\"tab\",\"tab\":\"hot\"}\n");
    else if (t == 1) ncm_send("{\"cmd\":\"tab\",\"tab\":\"soar\"}\n");
    else if (t == 2) ncm_send("{\"cmd\":\"tab\",\"tab\":\"liked\"}\n");
    else if (t == 4) {
        qr_size = 0;
        snprintf(qr_status, sizeof(qr_status), "Fetching QR code from NetEase...");
        ncm_send("{\"cmd\":\"qr_start\"}\n");
    }
    music_draw();
}

/* --- Public API --- */
void music_init(Display *dpy, int scr_num, Window root_win, const MacMusicAPI *api) {
    mu_dpy = dpy;
    mu_scr = scr_num;
    mu_root = root_win;
    if (api) mu_api = *api;
}

void music_shutdown(void) {
    if (ncm_in_fd >= 0) {
        ncm_send("{\"cmd\":\"quit\"}\n");
        close(ncm_in_fd);
        ncm_in_fd = -1;
    }
    if (ncm_out_fd >= 0) { close(ncm_out_fd); ncm_out_fd = -1; }
    if (ncm_pid > 0) {
        kill(ncm_pid, SIGTERM);
        waitpid(ncm_pid, NULL, WNOHANG);
        ncm_pid = -1;
    }
}

int music_is_open(void) { return mu_open; }
int music_is_playing(void) { return is_playing && !is_paused; }

void music_get_summary(char *out, size_t out_sz) {
    if (is_playing && !is_paused) {
        snprintf(out, out_sz, "▶ %s - %s", now_name, now_artist);
    } else if (is_playing && is_paused) {
        snprintf(out, out_sz, "‖ %s", now_name);
    } else {
        snprintf(out, out_sz, "搜歌 · 扫码 · 后台黑胶");
    }
}

void music_open(void) {
    if (mu_open || !mu_dpy) return;
    if (!mu_win) {
        XSetWindowAttributes a;
        a.override_redirect = True;
        a.background_pixel = WhitePixel(mu_dpy, mu_scr);
        a.border_pixel = BlackPixel(mu_dpy, mu_scr);
        a.event_mask = ButtonPressMask | ExposureMask;
        mu_win = XCreateWindow(mu_dpy, mu_root, MU_X, MU_Y, MU_W, MU_H, 0,
            CopyFromParent, InputOutput, CopyFromParent,
            CWOverrideRedirect | CWBackPixel | CWBorderPixel | CWEventMask, &a);
        Cursor cur = XCreateFontCursor(mu_dpy, XC_left_ptr);
        XDefineCursor(mu_dpy, mu_win, cur);
        mu_gc = XCreateGC(mu_dpy, mu_win, 0, NULL);
        if (xo_shm_init(&mu_surf, mu_dpy, mu_scr, MU_W, MU_H)) {
            mu_fb = mu_surf.px;
        }
    }
    mu_open = 1;
    mu_shift = 0;
    mu_ctrl = 0;
    last_anim_ms = mu_now_ms();
    last_blink_ms = last_anim_ms;
    if (mu_api.pause_mac) mu_api.pause_mac(1);

    ncm_ensure_started();

    XMapRaised(mu_dpy, mu_win);
    XGrabKeyboard(mu_dpy, mu_win, True, GrabModeAsync, GrabModeAsync, CurrentTime);
    music_draw();
}

void music_close(void) {
    if (!mu_open) return;
    if (cur_tab == 4) {
        ncm_send("{\"cmd\":\"qr_cancel\"}\n");
        cur_tab = 0;
    }
    if (mu_win && mu_dpy) {
        XUngrabKeyboard(mu_dpy, CurrentTime);
        XUnmapWindow(mu_dpy, mu_win);
        XSync(mu_dpy, False);
    }
    mu_open = 0;
    mu_shift = 0;
    mu_ctrl = 0;
    /* NOTE: ncm-backend.py & mpg123 keep playing cleanly in the background! */
    if (mu_api.pause_mac) mu_api.pause_mac(0);
}

void music_toggle(void) {
    if (mu_open) music_close();
    else music_open();
}

void music_play_search(const char *query, int open_ui) {
    if (!query || !query[0]) return;
    ncm_ensure_started();
    if (open_ui && !mu_open) music_open();
    char esc[256], cmd[320];
    json_esc(query, esc, sizeof(esc));
    snprintf(cmd, sizeof(cmd), "{\"cmd\":\"play_search\",\"q\":\"%s\"}\n", esc);
    ncm_send(cmd);
    if (mu_open) music_draw();
}

void music_cmd(const char *cmd) {
    if (!cmd) return;
    ncm_ensure_started();
    if (strcmp(cmd, "toggle") == 0)      ncm_send("{\"cmd\":\"toggle\"}\n");
    else if (strcmp(cmd, "next") == 0)   ncm_send("{\"cmd\":\"next\"}\n");
    else if (strcmp(cmd, "prev") == 0)   ncm_send("{\"cmd\":\"prev\"}\n");
    else if (strcmp(cmd, "stop") == 0)   ncm_send("{\"cmd\":\"stop\"}\n");
    else if (strcmp(cmd, "qr") == 0)     { if (!mu_open) music_open(); switch_tab(4); }
}

void music_on_child_exit(pid_t dead) {
    if (dead > 0 && dead == ncm_pid) {
        ncm_pid = -1;
        is_playing = 0;
        is_paused = 0;
        if (mu_open) music_draw();
    }
}

void music_tick(uint64_t now_ms) {
    /* Always poll backend pipe even when window is closed (background playback!) */
    poll_ncm();
    if (!mu_open) return;

    if (is_playing && !is_paused && now_ms > last_anim_ms && now_ms - last_anim_ms >= 500) {
        last_anim_ms = now_ms;
        vinyl_phase++;
        music_draw_vinyl_only();
    }
    if (search_focus && now_ms > last_blink_ms && now_ms - last_blink_ms >= 520) {
        last_blink_ms = now_ms;
        cursor_on = !cursor_on;
        music_draw_search_only();
    }
}

int music_handle_xevent(const XEvent *ev) {
    if (!mu_open) return 0;
    if (ev->type == Expose && ev->xexpose.window == mu_win) {
        if (ev->xexpose.count == 0) {
            xo_shm_put(&mu_surf, mu_dpy, mu_win, mu_gc, ev->xexpose.x, ev->xexpose.y,
                       ev->xexpose.width, ev->xexpose.height);
            XFlush(mu_dpy);
        }
        return 1;
    }
    if (ev->type == ButtonPress && ev->xbutton.window == mu_win) {
        int x = ev->xbutton.x, y = ev->xbutton.y;
        if (mu_in(x, y, R_CLOSE)) { music_close(); return 1; }
        if (mu_in(x, y, R_TAB_0)) { switch_tab(0); return 1; }
        if (mu_in(x, y, R_TAB_1)) { switch_tab(1); return 1; }
        if (mu_in(x, y, R_TAB_2)) { switch_tab(2); return 1; }
        if (mu_in(x, y, R_TAB_3)) { switch_tab(3); return 1; }
        if (mu_in(x, y, R_BTN_QR)) {
            if (mu_logged_in) {
                ncm_send("{\"cmd\":\"logout\"}\n");
            } else {
                switch_tab(cur_tab == 4 ? 0 : 4);
            }
            return 1;
        }
        if (mu_in(x, y, R_BTN_PREV)) { ncm_send("{\"cmd\":\"prev\"}\n"); return 1; }
        if (mu_in(x, y, R_BTN_PLAY)) { ncm_send("{\"cmd\":\"toggle\"}\n"); return 1; }
        if (mu_in(x, y, R_BTN_NEXT)) { ncm_send("{\"cmd\":\"next\"}\n"); return 1; }
        if (mu_in(x, y, R_BTN_MODE)) { ncm_send("{\"cmd\":\"mode\"}\n"); return 1; }

        if (cur_tab == 4) {
            if (mu_in(x, y, R_QR_REF))  { switch_tab(4); return 1; }
            if (mu_in(x, y, R_QR_BACK)) { switch_tab(0); return 1; }
            return 1;
        }
        if (cur_tab != 3) {
            if (mu_in(x, y, R_SEARCH)) { search_focus = 1; music_draw_search_only(); return 1; }
            if (mu_in(x, y, R_BTN_FIND)) { trigger_search(); return 1; }
            if (mu_in(x, y, R_SB_UP)) {
                if (list_top > 0) { list_top -= 3; if (list_top < 0) list_top = 0; music_draw_list_only(); }
                return 1;
            }
            if (mu_in(x, y, R_SB_DN)) {
                int max_top = num_tracks > VIS_ROWS ? num_tracks - VIS_ROWS : 0;
                if (list_top < max_top) { list_top += 3; if (list_top > max_top) list_top = max_top; music_draw_list_only(); }
                return 1;
            }
            if (mu_in(x, y, R_LIST)) {
                int was_sf = search_focus;
                search_focus = 0;
                int r = (y - (R_LIST.y + 6)) / 38;
                int idx = list_top + r;
                if (r >= 0 && r < VIS_ROWS && idx >= 0 && idx < num_tracks) {
                    sel_idx = idx;
                    play_selected();
                    if (was_sf) music_draw_search_only();
                    music_draw_list_only();
                }
                return 1;
            }
        }
        return 1;
    }
    return 0;
}

int music_handle_key(int code, int val) {
    if (!mu_open) return 0;

    if (code == KEY_LEFTSHIFT || code == KEY_RIGHTSHIFT) { mu_shift = (val != 0); return 1; }
    if (code == KEY_LEFTCTRL  || code == KEY_RIGHTCTRL)  { mu_ctrl  = (val != 0); return 1; }
    if (val == 0) return 1;

    /* OLPC XO-1 physical bezel: BTN_SOUTH=×(Back/Close), BTN_EAST=✓(Confirm/Play) */
    if (code == KEY_ESC || code == BTN_SOUTH) {
        if (val != 1) return 1;
        if (cur_tab == 4) { switch_tab(0); return 1; }
        music_close();
        return 1;
    }

    if (code == KEY_TAB && val == 1) {
        switch_tab(cur_tab == 3 ? 0 : 3);
        return 1;
    }

    if (code == KEY_UP || code == BTN_DPAD_UP) {
        if (sel_idx > 0) {
            int was_sf = search_focus;
            sel_idx--;
            if (sel_idx < list_top) list_top = sel_idx;
            search_focus = 0;
            if (was_sf) music_draw_search_only();
            music_draw_list_only();
        }
        return 1;
    }
    if (code == KEY_DOWN || code == BTN_DPAD_DOWN) {
        if (sel_idx + 1 < num_tracks) {
            int was_sf = search_focus;
            sel_idx++;
            if (sel_idx >= list_top + VIS_ROWS) list_top = sel_idx - VIS_ROWS + 1;
            search_focus = 0;
            if (was_sf) music_draw_search_only();
            music_draw_list_only();
        }
        return 1;
    }

    if (!search_focus && (code == KEY_LEFT || code == BTN_DPAD_LEFT) && val == 1) {
        ncm_send("{\"cmd\":\"prev\"}\n");
        return 1;
    }
    if (!search_focus && (code == KEY_RIGHT || code == BTN_DPAD_RIGHT) && val == 1) {
        ncm_send("{\"cmd\":\"next\"}\n");
        return 1;
    }

    if ((code == KEY_ENTER || code == BTN_EAST) && val == 1) {
        if (search_focus && search_len > 0) trigger_search();
        else play_selected();
        return 1;
    }

    if (code == KEY_SPACE && val == 1 && !search_focus) {
        ncm_send("{\"cmd\":\"toggle\"}\n");
        return 1;
    }

    if (code == KEY_BACKSPACE) {
        if (search_len > 0) {
            search_buf[--search_len] = '\0';
            search_focus = 1;
            music_draw_search_only();
        }
        return 1;
    }

    char ch = mu_key_to_ascii(code, mu_shift);
    if (ch && search_len < (int)sizeof(search_buf) - 2) {
        int need_full = (cur_tab == 3 || cur_tab == 4);
        if (need_full) cur_tab = 0;
        search_focus = 1;
        search_buf[search_len++] = ch;
        search_buf[search_len] = '\0';
        if (need_full) music_draw();
        else music_draw_search_only();
    }
    return 1;
}
