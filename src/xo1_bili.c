/*
 * xo1_bili.c - Authentic 1984 1-bit Macintosh Bilibili ("Bili 1984") Video App
 *
 * True Video-App Two-View Experience (NOT a split music list!):
 *   1. VIEW_FEED (3x2 Video Thumbnail Wall):
 *      - 6 large 1-bit Atkinson-dithered video cover cards (272x153) per page,
 *        duration badge in corner, bold title + UP author, search bar, Prev/Next page.
 *   2. VIEW_CINEMA (800x450 Full-Window 1984 QuickTime Cinema):
 *      - Huge 800x450 16:9 widescreen 1-bit Atkinson screen (exact 2x2 integer scaled
 *        from 400x225 lock-free /dev/shm/bili-frame.1bit -> faster + punchy 1984 cinema!)
 *      - 5-lane scrolling 1-bit Danmaku flying across the entire 800px screen
 *      - Sleek 1984 QuickTime Movie Controller strip tucked cleanly underneath
 *   3. VIEW_QR (1-bit Bilibili QR Login Dialog)
 */

#define _GNU_SOURCE
#include "xo1_bili.h"
#include "xo1_shell.h"
#include "xo1_shm.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <linux/input.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/cursorfont.h>

#define BL_W 920
#define BL_H 680
#define BL_X ((1200 - BL_W) / 2)
#define BL_Y ((900  - BL_H) / 2)

#define VID_W 400
#define VID_H 225
#define VID_STRIDE (VID_W / 8)
#define SHM_PATH "/dev/shm/bili-frame.1bit"
#define SHM_MAGIC 0x34383932u

#define TH_W 272
#define TH_H 153
#define TH_STRIDE (TH_W / 8) /* 34 bytes/row */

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

#define MAX_VIDS 24
#define MAX_DM   240

typedef struct {
    uint32_t magic;
    volatile uint32_t seq;
    uint32_t w;
    uint32_t h;
    uint8_t bits[VID_STRIDE * VID_H];
} BiliShmFrame;

typedef struct { int x, y, w, h; } BlRect;
static inline int bl_in(int px, int py, BlRect r) {
    return px >= r.x && px < r.x + r.w && py >= r.y && py < r.y + r.h;
}

typedef struct {
    char bvid[24];
    char title[120];
    char up[64];
    int dur;
} BiliItem;

typedef struct {
    float t;
    char text[96];
} DmItem;

enum { VIEW_FEED = 0, VIEW_CINEMA = 1, VIEW_QR = 2 };

/* X11 & Framebuffer */
static Display *bl_dpy = NULL;
static int bl_scr = 0;
static Window bl_root = 0;
static Window bl_win = 0;
static GC bl_gc = 0;
static XoShmBuf bl_surf;
static uint16_t *bl_fb = NULL;
static MacBiliAPI bl_api;

static int bl_open = 0;
static int bl_shift = 0;

/* Shared 1-bit Cinema Frame (400x225 -> 2x2 scaled to 800x450) */
static BiliShmFrame *bl_shm = NULL;
static ino_t bl_shm_ino = 0;
static uint32_t last_shm_seq = 0;
static uint8_t cover_bits[VID_STRIDE * VID_H];
static int cover_valid = 0;

/* 6 Grid Thumbnails (272x153 each) */
static uint8_t thumb_bits[6][TH_STRIDE * TH_H];
static int thumb_valid[6];

/* Backend Pipe */
static pid_t py_pid = -1;
static int py_in_fd = -1;
static int py_out_fd = -1;
static char py_rx[98304];
static int py_rx_len = 0;

/* State */
static int bl_logged_in = 0;
static char bl_user[64] = "";
static int cur_view = VIEW_FEED;
static int cur_tab = 0; /* 0=Popular, 1=Ranking, 2=Tech/History */
static int opt_danmaku = 1;
static int opt_audio_only = 0;

static char list_title[80] = "Bilibili Popular";
static BiliItem vids[MAX_VIDS];
static int num_vids = 0;
static int cur_page = 0;
static int sel_slot = 0; /* 0..5 on current page */

static int is_playing = 0;
static int is_paused = 0;
static int cur_sec = 0;
static int dur_sec = 0;
static float cur_fps = 0.0f;
static char now_bvid[24] = "";
static char now_title[128] = "";
static char now_up[64] = "";
static char status_msg[140] = "Bili 1984 Ready";

/* Danmaku */
static DmItem dm_list[MAX_DM];
static int num_dm = 0;
static uint64_t dm_base_ms = 0;
static int dm_base_sec = 0;

/* QR Login */
static int qr_size = 0;
static char qr_bits[4096];
static char qr_status[140] = "Scan with Bilibili App";

/* Search Box */
static char search_buf[128] = "";
static int search_len = 0;
static int search_focus = 0;
static int cursor_on = 1;
static uint64_t last_blink_ms = 0;
static uint64_t last_dm_draw_ms = 0;

/* --- Layout Rects (window body 916x676) --- */
static const BlRect R_CLOSE     = {  12,   5,  28, 28 };
/* Feed Top Bar */
static const BlRect R_TAB_0     = {  14,  42,  86, 26 };
static const BlRect R_TAB_1     = { 106,  42,  86, 26 };
static const BlRect R_TAB_2     = { 198,  42,  92, 26 };
static const BlRect R_SEARCH    = { 304,  40, 354, 30 };
static const BlRect R_BTN_GO    = { 664,  40,  58, 30 };
static const BlRect R_BTN_QR    = { 754,  42, 148, 26 };

/* Feed 3x2 Cards: each card 286x240, margins x=16, gap=12; y=86, gap=14 */
static BlRect card_rect(int slot) {
    int col = slot % 3;
    int row = slot / 3;
    BlRect r = { 16 + col * 298, 86 + row * 252, 286, 240 };
    return r;
}
static const BlRect R_PG_PREV   = {  16, 600, 114, 30 };
static const BlRect R_PG_NEXT   = { 140, 600, 114, 30 };
static const BlRect R_BACK_PLAY = { 696, 600, 206, 30 };

/* Cinema Mode: HUGE 800x450 Screen centered horizontally! */
static const BlRect R_CIN_BACK  = {  14,  42, 108, 26 };
static const BlRect R_CHK_DM    = { 138,  42, 114, 26 };
static const BlRect R_CHK_AO    = { 260,  42, 128, 26 };
static const BlRect R_CIN_TV    = {  58,  78, 800, 450 };

/* Sleek 1984 QuickTime Movie Controller Strip directly beneath Cinema screen */
static const BlRect R_QT_REW    = {  58, 578,  66, 32 };
static const BlRect R_QT_PLAY   = { 130, 576,  86, 36 };
static const BlRect R_QT_FWD    = { 222, 578,  66, 32 };
static const BlRect R_QT_STOP   = { 792, 578,  66, 32 };

static const BlRect R_QR_REF    = { 336, 540, 114, 34 };
static const BlRect R_QR_BACK   = { 466, 540, 114, 34 };

/* --- 1-bit Primitives --- */
static inline void b_set(int x, int y, uint16_t c) {
    if ((unsigned)x < BL_W && (unsigned)y < BL_H) bl_fb[y * BL_W + x] = c;
}

static void b_fill(int x, int y, int w, int h, uint16_t c) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > BL_W) w = BL_W - x;
    if (y + h > BL_H) h = BL_H - y;
    if (w <= 0 || h <= 0) return;
    for (int j = y; j < y + h; j++) {
        uint16_t *row = bl_fb + j * BL_W + x;
        for (int i = 0; i < w; i++) row[i] = c;
    }
}

static void b_stipple(int x, int y, int w, int h) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > BL_W) w = BL_W - x;
    if (y + h > BL_H) h = BL_H - y;
    if (w <= 0 || h <= 0) return;
    for (int j = y; j < y + h; j++) {
        uint16_t *row = bl_fb + j * BL_W;
        for (int i = x; i < x + w; i++) row[i] = ((i ^ j) & 1) ? BLK : WHT;
    }
}

static void b_dim_stipple(int x, int y, int w, int h) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > BL_W) w = BL_W - x;
    if (y + h > BL_H) h = BL_H - y;
    for (int j = y; j < y + h; j++) {
        uint16_t *row = bl_fb + j * BL_W;
        for (int i = x; i < x + w; i++) if ((i ^ j) & 1) row[i] = WHT;
    }
}

static void b_rect(int x, int y, int w, int h, int t, uint16_t c) {
    b_fill(x, y, w, t, c);
    b_fill(x, y + h - t, w, t, c);
    b_fill(x, y, t, h, c);
    b_fill(x + w - t, y, t, h, c);
}

static void b_rrect(int x, int y, int w, int h, int fill_blk, int border_t) {
    uint16_t bg = fill_blk ? BLK : WHT;
    b_fill(x + 2, y + 2, w - 4, h - 4, bg);
    b_rect(x, y, w, h, border_t, BLK);
    b_fill(x, y, 2, 2, WHT);
    b_fill(x + w - 2, y, 2, 2, WHT);
    b_fill(x, y + h - 2, 2, 2, WHT);
    b_fill(x + w - 2, y + h - 2, 2, 2, WHT);
    b_fill(x + 1, y + 1, 2, 2, BLK);
    b_fill(x + w - 3, y + 1, 2, 2, BLK);
    b_fill(x + 1, y + h - 3, 2, 2, BLK);
    b_fill(x + w - 3, y + h - 3, 2, 2, BLK);
}

static void b_text(int slot, int x, int baseline_y, int max_w, const char *s, uint16_t col) {
    shell_draw_text_1bit_slot(bl_fb, BL_W, BL_H, slot, x, baseline_y, max_w, s, col);
}

static void b_text_center(int slot, int rx, int rw, int baseline_y, const char *s, uint16_t col) {
    int tw = shell_text_width_slot(slot, s);
    int tx = rx + (rw - tw) / 2;
    if (tx < rx + 2) tx = rx + 2;
    b_text(slot, tx, baseline_y, rw - 4, s, col);
}

static void draw_chk(BlRect r, const char *label, int checked) {
    int bx = r.x + 2, by = r.y + 6;
    b_fill(bx, by, 14, 14, WHT);
    b_rect(bx, by, 14, 14, 2, BLK);
    if (checked) {
        for (int i = 2; i < 12; i++) {
            b_fill(bx + i, by + i, 2, 1, BLK);
            b_fill(bx + 12 - i, by + i, 2, 1, BLK);
        }
    }
    b_text(SF_BOLD_13, bx + 20, r.y + 18, r.w - 22, label, BLK);
}

static uint64_t bl_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static const uint16_t ICON_TV[16] = {
    0x1008, 0x0810, 0x0420, 0x7FFE, 0x8001, 0x9FF9, 0x9009, 0x9429,
    0x9009, 0x9189, 0x9FF9, 0x8001, 0x7FFE, 0x2004, 0x0000, 0x0000,
};

static void draw_icon16(int x, int y, const uint16_t rows[16], uint16_t col) {
    for (int r = 0; r < 16; r++)
        for (int c = 0; c < 16; c++)
            if (rows[r] & (0x8000 >> c)) b_set(x + c, y + r, col);
}

static void fmt_mmss(int sec, char *out, size_t sz) {
    if (sec < 0) sec = 0;
    snprintf(out, sz, "%02d:%02d", sec / 60, sec % 60);
}

static void ensure_shm_mapped(void) {
    struct stat st;
    if (stat(SHM_PATH, &st) != 0) return;
    if (bl_shm && bl_shm_ino == st.st_ino) return;
    if (bl_shm) {
        munmap(bl_shm, sizeof(BiliShmFrame));
        bl_shm = NULL;
        bl_shm_ino = 0;
    }
    int fd = open(SHM_PATH, O_RDONLY);
    if (fd < 0) return;
    BiliShmFrame *m = mmap(NULL, sizeof(BiliShmFrame), PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (m != MAP_FAILED && m->magic == SHM_MAGIC) {
        bl_shm = m;
        bl_shm_ino = st.st_ino;
    } else if (m != MAP_FAILED) {
        munmap(m, sizeof(BiliShmFrame));
    }
}

/* Crisp 1:1 blit for 272x153 grid thumbnails */
static void blit_1bit_thumb(int ox, int oy, const uint8_t *bits) {
    for (int y = 0; y < TH_H; y++) {
        uint16_t *dst = bl_fb + (oy + y) * BL_W + ox;
        const uint8_t *src = bits + y * TH_STRIDE;
        for (int bx = 0; bx < TH_STRIDE; bx++) {
            uint8_t byte = src[bx];
            dst[0] = (byte & 0x80) ? BLK : WHT;
            dst[1] = (byte & 0x40) ? BLK : WHT;
            dst[2] = (byte & 0x20) ? BLK : WHT;
            dst[3] = (byte & 0x10) ? BLK : WHT;
            dst[4] = (byte & 0x08) ? BLK : WHT;
            dst[5] = (byte & 0x04) ? BLK : WHT;
            dst[6] = (byte & 0x02) ? BLK : WHT;
            dst[7] = (byte & 0x01) ? BLK : WHT;
            dst += 8;
        }
    }
}

/* Ultra-fast 32-bit double-pixel 2x2 scale blit: 400x225 -> HUGE 800x450 Cinema Screen! */
static void blit_1bit_2x_cinema(int ox, int oy, const uint8_t *bits) {
    static const uint32_t lut2[2] = { 0xFFFFFFFFu, 0x00000000u };
    for (int y = 0; y < VID_H; y++) {
        uint32_t *d0 = (uint32_t *)(bl_fb + (oy + y * 2) * BL_W + ox);
        uint32_t *d1 = (uint32_t *)(bl_fb + (oy + y * 2 + 1) * BL_W + ox);
        const uint8_t *src = bits + y * VID_STRIDE;
        for (int bx = 0; bx < VID_STRIDE; bx++) {
            uint8_t byte = src[bx];
            uint32_t c0 = lut2[(byte >> 7) & 1], c1 = lut2[(byte >> 6) & 1];
            uint32_t c2 = lut2[(byte >> 5) & 1], c3 = lut2[(byte >> 4) & 1];
            uint32_t c4 = lut2[(byte >> 3) & 1], c5 = lut2[(byte >> 2) & 1];
            uint32_t c6 = lut2[(byte >> 1) & 1], c7 = lut2[byte & 1];
            d0[0] = c0; d0[1] = c1; d0[2] = c2; d0[3] = c3;
            d0[4] = c4; d0[5] = c5; d0[6] = c6; d0[7] = c7;
            d1[0] = c0; d1[1] = c1; d1[2] = c2; d1[3] = c3;
            d1[4] = c4; d1[5] = c5; d1[6] = c6; d1[7] = c7;
            d0 += 8; d1 += 8;
        }
    }
}

static void draw_cinema_tv(uint64_t now_ms) {
    b_rect(R_CIN_TV.x - 2, R_CIN_TV.y - 2, R_CIN_TV.w + 4, R_CIN_TV.h + 4, 2, BLK);

    ensure_shm_mapped();
    int have_live = (is_playing && !opt_audio_only && bl_shm && bl_shm->seq > 0);
    if (have_live) {
        blit_1bit_2x_cinema(R_CIN_TV.x, R_CIN_TV.y, bl_shm->bits);
        last_shm_seq = bl_shm->seq;
    } else if (cover_valid) {
        blit_1bit_2x_cinema(R_CIN_TV.x, R_CIN_TV.y, cover_bits);
        if (opt_audio_only && is_playing) {
            int bx = R_CIN_TV.x + 190, by = R_CIN_TV.y + 196, bw = 420, bh = 52;
            b_fill(bx + 4, by + 4, bw, bh, BLK);
            b_fill(bx, by, bw, bh, WHT);
            b_rect(bx, by, bw, bh, 2, BLK);
            b_text_center(SF_BOLD_15, bx, bw, by + 32, "AUDIO-ONLY PODCAST (Background OK)", BLK);
        }
    } else {
        b_stipple(R_CIN_TV.x, R_CIN_TV.y, R_CIN_TV.w, R_CIN_TV.h);
        int bx = R_CIN_TV.x + 220, by = R_CIN_TV.y + 174, bw = 360, bh = 96;
        b_fill(bx + 4, by + 4, bw, bh, BLK);
        b_fill(bx, by, bw, bh, WHT);
        b_rect(bx, by, bw, bh, 2, BLK);
        b_text_center(SF_BOLD_18, bx, bw, by + 42, "Loading 1984 Cinema...", BLK);
        b_text_center(SF_REG_13,  bx, bw, by + 72, status_msg, BLK);
    }

    /* 5-Lane Scrolling 1-Bit Danmaku flying across the entire 800px Cinema! */
    if (opt_danmaku && is_playing && !opt_audio_only && num_dm > 0) {
        float play_t = (float)dm_base_sec;
        if (!is_paused && dm_base_ms > 0) play_t += (float)(now_ms - dm_base_ms) / 1000.0f;
        const float span = 7.5f;
        for (int i = 0; i < num_dm; i++) {
            float dt = play_t - dm_list[i].t;
            if (dt < 0.0f || dt > span) continue;
            int lane = i % 6;
            int tw = shell_text_width_slot(SF_BOLD_15, dm_list[i].text);
            int px = R_CIN_TV.x + R_CIN_TV.w - (int)((dt / span) * (float)(R_CIN_TV.w + tw + 20));
            int py = R_CIN_TV.y + 12 + lane * 28;
            int c0 = (px < R_CIN_TV.x + 2) ? (R_CIN_TV.x + 2) : px;
            int c1 = (px + tw + 12 > R_CIN_TV.x + R_CIN_TV.w - 2) ? (R_CIN_TV.x + R_CIN_TV.w - 2) : (px + tw + 12);
            if (c1 - c0 > 14) {
                b_fill(c0, py, c1 - c0, 24, BLK);
                b_rect(c0, py, c1 - c0, 24, 1, WHT);
                if (px >= R_CIN_TV.x + 2) {
                    b_text(SF_BOLD_15, px + 6, py + 18, (R_CIN_TV.x + R_CIN_TV.w - 4) - (px + 6), dm_list[i].text, WHT);
                }
            }
        }
    }
}

static void draw_bili_search_box(void) {
    b_fill(R_SEARCH.x, R_SEARCH.y, R_SEARCH.w, R_SEARCH.h, WHT);
    b_rect(R_SEARCH.x, R_SEARCH.y, R_SEARCH.w, R_SEARCH.h, search_focus ? 2 : 1, BLK);
    b_text(SF_BOLD_15, R_SEARCH.x + 8, R_SEARCH.y + 21, 16, ">", BLK);
    if (search_len == 0) {
        b_text(SF_REG_13, R_SEARCH.x + 24, R_SEARCH.y + 20, R_SEARCH.w - 30, "Type to search Bilibili videos...", BLK);
        b_dim_stipple(R_SEARCH.x + 22, R_SEARCH.y + 4, R_SEARCH.w - 26, R_SEARCH.h - 8);
        if (search_focus && cursor_on) b_fill(R_SEARCH.x + 23, R_SEARCH.y + 6, 2, 18, BLK);
    } else {
        b_text(SF_MONO_13, R_SEARCH.x + 24, R_SEARCH.y + 20, R_SEARCH.w - 32, search_buf, BLK);
        if (cursor_on) {
            int cx = R_SEARCH.x + 24 + shell_text_width_slot(SF_MONO_13, search_buf) + 2;
            if (cx < R_SEARCH.x + R_SEARCH.w - 6) b_fill(cx, R_SEARCH.y + 6, 6, 18, BLK);
        }
    }
}

static void draw_bili_feed_card(int slot) {
    int idx = cur_page * 6 + slot;
    if (slot < 0 || slot >= 6 || idx >= num_vids) return;
    BiliItem *v = &vids[idx];
    BlRect cr = card_rect(slot);
    int sel = (slot == sel_slot && !search_focus);

    /* Clear card + 4px drop-shadow area before drawing */
    b_fill(cr.x, cr.y, cr.w + 4, cr.h + 4, WHT);
    if (sel) b_fill(cr.x + 4, cr.y + 4, cr.w, cr.h, BLK);
    b_fill(cr.x, cr.y, cr.w, cr.h, sel ? BLK : WHT);
    b_rect(cr.x, cr.y, cr.w, cr.h, sel ? 3 : 1, BLK);

    int tx = cr.x + 7, ty = cr.y + 7;
    if (thumb_valid[slot]) {
        blit_1bit_thumb(tx, ty, thumb_bits[slot]);
    } else {
        b_stipple(tx, ty, TH_W, TH_H);
        b_fill(tx + 94, ty + 62, 84, 28, WHT);
        b_rect(tx + 94, ty + 62, 84, 28, 1, BLK);
        b_text_center(SF_BOLD_13, tx + 94, 84, ty + 80, "1-BIT", BLK);
    }
    b_rect(tx, ty, TH_W, TH_H, 1, sel ? WHT : BLK);

    char dstr[16];
    fmt_mmss(v->dur, dstr, sizeof(dstr));
    b_fill(tx + TH_W - 48, ty + TH_H - 20, 44, 16, BLK);
    b_rect(tx + TH_W - 48, ty + TH_H - 20, 44, 16, 1, WHT);
    b_text_center(SF_MONO_13, tx + TH_W - 48, 44, ty + TH_H - 7, dstr, WHT);

    uint16_t fg = sel ? WHT : BLK;
    b_text(SF_BOLD_13, cr.x + 8, cr.y + 180, cr.w - 16, v->title, fg);
    const char *p2 = v->title;
    int w1 = 0;
    while (*p2) {
        const char *prev = p2;
        int adv = shell_next_utf8_adv(SF_BOLD_13, &p2);
        if (w1 + adv > cr.w - 18) { p2 = prev; break; }
        w1 += adv;
    }
    if (*p2) b_text(SF_BOLD_13, cr.x + 8, cr.y + 199, cr.w - 16, p2, fg);
    char upb[80];
    snprintf(upb, sizeof(upb), "UP: %s", v->up);
    b_text(SF_REG_13, cr.x + 8, cr.y + 224, cr.w - 16, upb, fg);
}

/* --- Main 1984 Video App Renderer --- */
static void bili_draw(void) {
    if (!bl_open || !bl_dpy || !bl_win || !bl_fb) return;
    uint64_t now = bl_now_ms();

    b_stipple(0, 0, BL_W, BL_H);
    b_fill(4, 4, BL_W - 4, BL_H - 4, BLK);
    int bw = BL_W - 4, bh = BL_H - 4;
    b_fill(0, 0, bw, bh, WHT);
    b_rect(0, 0, bw, bh, 2, BLK);

    /* === Pinstripe Title Bar === */
    b_fill(0, 35, bw, 2, BLK);
    for (int py = 6; py <= 28; py += 4) b_fill(6, py, bw - 12, 2, BLK);
    b_fill(14, 7, 22, 22, WHT);
    b_rect(16, 9, 18, 18, 2, BLK);

    char title[96];
    if (cur_view == VIEW_CINEMA) {
        snprintf(title, sizeof(title), "Bili 1984 Cinema%s",
                 opt_audio_only ? "  [Podcast]" : (is_playing && !is_paused ? "  [Playing]" : ""));
    } else if (cur_view == VIEW_QR) {
        snprintf(title, sizeof(title), "Bili 1984 - QR Login");
    } else {
        snprintf(title, sizeof(title), "Bili 1984 - %s", list_title);
    }
    int tw = shell_text_width_slot(SF_BOLD_18, title);
    if (tw > 520) tw = 520;
    int box_w = tw + 46;
    int bx = (bw - box_w) / 2;
    b_fill(bx, 4, box_w, 29, WHT);
    draw_icon16(bx + 10, 10, ICON_TV, BLK);
    b_text(SF_BOLD_18, bx + 32, 25, tw + 8, title, BLK);

    b_fill(2, 74, bw - 4, 1, BLK);

    if (cur_view == VIEW_CINEMA) {
        /* === VIEW 2: 1984 QUICKTIME CINEMA THEATER (800x450 HUGE SCREEN!) === */
        b_rrect(R_CIN_BACK.x, R_CIN_BACK.y, R_CIN_BACK.w, R_CIN_BACK.h, 0, 2);
        b_text_center(SF_BOLD_13, R_CIN_BACK.x, R_CIN_BACK.w, R_CIN_BACK.y + 18, "< Feed", BLK);
        draw_chk(R_CHK_DM, "Danmaku", opt_danmaku);
        draw_chk(R_CHK_AO, "Audio Only", opt_audio_only);

        char fps_b[64];
        if (is_playing && !opt_audio_only)
            snprintf(fps_b, sizeof(fps_b), "1-Bit Atkinson  |  Slideshow");
        else
            snprintf(fps_b, sizeof(fps_b), "%.60s", status_msg);
        int fw2 = shell_text_width_slot(SF_MONO_13, fps_b);
        b_text(SF_MONO_13, bw - 18 - fw2, 60, 320, fps_b, BLK);

        /* Huge 800x450 Cinema Screen */
        draw_cinema_tv(now);

        /* Compact 1-Line Caption Bar */
        b_text(SF_BOLD_15, R_CIN_TV.x, R_CIN_TV.y + R_CIN_TV.h + 24, 620, now_title, BLK);
        char upb[96];
        snprintf(upb, sizeof(upb), "UP: %s", now_up);
        int upw = shell_text_width_slot(SF_REG_13, upb);
        b_text(SF_REG_13, R_CIN_TV.x + R_CIN_TV.w - upw, R_CIN_TV.y + R_CIN_TV.h + 23, 200, upb, BLK);

        /* Sleek 1984 QuickTime Movie Controller Strip */
        b_rrect(R_QT_REW.x, R_QT_REW.y, R_QT_REW.w, R_QT_REW.h, 0, 2);
        b_text_center(SF_BOLD_13, R_QT_REW.x, R_QT_REW.w, R_QT_REW.y + 21, "<< 15s", BLK);

        b_rrect(R_QT_PLAY.x, R_QT_PLAY.y, R_QT_PLAY.w, R_QT_PLAY.h, 0, 3);
        b_rrect(R_QT_PLAY.x + 4, R_QT_PLAY.y + 4, R_QT_PLAY.w - 8, R_QT_PLAY.h - 8, 0, 1);
        b_text_center(SF_BOLD_15, R_QT_PLAY.x + 4, R_QT_PLAY.w - 8, R_QT_PLAY.y + 24,
                      (is_playing && !is_paused) ? "Pause" : "Play", BLK);

        b_rrect(R_QT_FWD.x, R_QT_FWD.y, R_QT_FWD.w, R_QT_FWD.h, 0, 2);
        b_text_center(SF_BOLD_13, R_QT_FWD.x, R_QT_FWD.w, R_QT_FWD.y + 21, "15s >>", BLK);

        /* QuickTime Scrubber Track between +15s and Stop */
        int sx = 300, sy = 584, sw = 480;
        char t_cur[16], t_dur[16];
        fmt_mmss(cur_sec, t_cur, sizeof(t_cur));
        fmt_mmss(dur_sec, t_dur, sizeof(t_dur));
        b_text(SF_MONO_13, sx, sy + 13, 52, t_cur, BLK);
        int dw = shell_text_width_slot(SF_MONO_13, t_dur);
        b_text(SF_MONO_13, sx + sw - dw, sy + 13, 52, t_dur, BLK);

        int tr_x = sx + 52, tr_w = sw - 108;
        b_stipple(tr_x, sy + 2, tr_w, 14);
        b_rect(tr_x, sy + 2, tr_w, 14, 2, BLK);
        if (dur_sec > 0 && cur_sec > 0) {
            int f = (cur_sec * (tr_w - 4)) / dur_sec;
            if (f > tr_w - 4) f = tr_w - 4;
            if (f > 0) b_fill(tr_x + 2, sy + 4, f, 10, BLK);
        }

        b_rrect(R_QT_STOP.x, R_QT_STOP.y, R_QT_STOP.w, R_QT_STOP.h, 0, 1);
        b_text_center(SF_BOLD_13, R_QT_STOP.x, R_QT_STOP.w, R_QT_STOP.y + 21, "Stop", BLK);

        b_fill(2, bh - 26, bw - 4, 1, BLK);
        b_text_center(SF_REG_13, 4, bw - 8, bh - 8,
                      "[Space] Pause   [Left/Right] Seek 15s   [Tab] Danmaku   [A] Audio-Only Podcast   [Esc] Back to Video Wall", BLK);
    } else if (cur_view == VIEW_QR) {
        /* === VIEW 3: 1-BIT BILIBILI QR LOGIN === */
        b_text_center(SF_BOLD_22, 0, bw, 130, "Sign in to Bilibili", BLK);
        b_text_center(SF_REG_15,  0, bw, 162, "Scan with the Bilibili mobile app to unlock History & personalized feeds.", BLK);
        b_text_center(SF_REG_13,  0, bw, 186, "Cookie saved locally only (/opt/mac/bili.cookie, 600).", BLK);

        int qbox = 264;
        int qx = (bw - qbox) / 2, qy = 212;
        b_fill(qx + 4, qy + 4, qbox, qbox, BLK);
        b_fill(qx, qy, qbox, qbox, WHT);
        b_rect(qx, qy, qbox, qbox, 2, BLK);
        if (qr_size > 0) {
            int cell = (qbox - 24) / qr_size;
            if (cell < 2) cell = 2;
            int tot = cell * qr_size;
            int ox = qx + (qbox - tot) / 2, oy = qy + (qbox - tot) / 2;
            for (int r = 0; r < qr_size; r++)
                for (int c = 0; c < qr_size; c++)
                    if (qr_bits[r * qr_size + c] == '1')
                        b_fill(ox + c * cell, oy + r * cell, cell, cell, BLK);
        } else {
            b_text_center(SF_BOLD_15, qx, qbox, qy + 136, "Generating QR...", BLK);
        }
        b_text_center(SF_BOLD_15, 0, bw, qy + qbox + 38, qr_status, BLK);
        b_rrect(R_QR_REF.x, R_QR_REF.y, R_QR_REF.w, R_QR_REF.h, 0, 2);
        b_text_center(SF_BOLD_13, R_QR_REF.x, R_QR_REF.w, R_QR_REF.y + 22, "Refresh QR", BLK);
        b_rrect(R_QR_BACK.x, R_QR_BACK.y, R_QR_BACK.w, R_QR_BACK.h, 0, 1);
        b_text_center(SF_BOLD_13, R_QR_BACK.x, R_QR_BACK.w, R_QR_BACK.y + 22, "Back", BLK);

        b_fill(2, bh - 26, bw - 4, 1, BLK);
        b_text_center(SF_REG_13, 4, bw - 8, bh - 8, "[Esc] Return to Video Wall", BLK);
    } else {
        /* === VIEW 1: TRUE BILIBILI 3x2 VIDEO COVER THUMBNAIL WALL === */
        b_rrect(R_TAB_0.x, R_TAB_0.y, R_TAB_0.w, R_TAB_0.h, cur_tab == 0, 1);
        b_text_center(SF_BOLD_13, R_TAB_0.x, R_TAB_0.w, R_TAB_0.y + 18, "Popular", cur_tab == 0 ? WHT : BLK);
        b_rrect(R_TAB_1.x, R_TAB_1.y, R_TAB_1.w, R_TAB_1.h, cur_tab == 1, 1);
        b_text_center(SF_BOLD_13, R_TAB_1.x, R_TAB_1.w, R_TAB_1.y + 18, "Ranking", cur_tab == 1 ? WHT : BLK);
        b_rrect(R_TAB_2.x, R_TAB_2.y, R_TAB_2.w, R_TAB_2.h, cur_tab == 2, 1);
        b_text_center(SF_BOLD_13, R_TAB_2.x, R_TAB_2.w, R_TAB_2.y + 18,
                      bl_logged_in ? "History" : "Tech", cur_tab == 2 ? WHT : BLK);

        /* Search Bar */
        draw_bili_search_box();
        b_rrect(R_BTN_GO.x, R_BTN_GO.y, R_BTN_GO.w, R_BTN_GO.h, 0, 2);
        b_text_center(SF_BOLD_13, R_BTN_GO.x, R_BTN_GO.w, R_BTN_GO.y + 20, "Go", BLK);

        if (bl_logged_in) {
            char ub[80];
            snprintf(ub, sizeof(ub), "%s [Out]", bl_user[0] ? bl_user : "Signed In");
            b_rrect(R_BTN_QR.x, R_BTN_QR.y, R_BTN_QR.w, R_BTN_QR.h, 0, 1);
            b_text_center(SF_BOLD_13, R_BTN_QR.x, R_BTN_QR.w, R_BTN_QR.y + 18, ub, BLK);
        } else {
            b_rrect(R_BTN_QR.x, R_BTN_QR.y, R_BTN_QR.w, R_BTN_QR.h, 0, 2);
            b_text_center(SF_BOLD_13, R_BTN_QR.x, R_BTN_QR.w, R_BTN_QR.y + 18, "QR Login", BLK);
        }

        /* 3x2 Video Thumbnail Cards! */
        if (num_vids == 0) {
            b_text_center(SF_BOLD_18, 0, bw, 340, "Loading Bilibili Video Wall...", BLK);
        } else {
            for (int slot = 0; slot < 6; slot++) {
                if (cur_page * 6 + slot >= num_vids) break;
                draw_bili_feed_card(slot);
            }
        }

        /* Bottom Page Navigation + Resume Cinema Bar */
        int max_pages = (num_vids + 5) / 6;
        if (max_pages < 1) max_pages = 1;
        b_rrect(R_PG_PREV.x, R_PG_PREV.y, R_PG_PREV.w, R_PG_PREV.h, 0, 1);
        b_text_center(SF_BOLD_13, R_PG_PREV.x, R_PG_PREV.w, R_PG_PREV.y + 20, "< Prev Page", BLK);
        b_rrect(R_PG_NEXT.x, R_PG_NEXT.y, R_PG_NEXT.w, R_PG_NEXT.h, 0, 1);
        b_text_center(SF_BOLD_13, R_PG_NEXT.x, R_PG_NEXT.w, R_PG_NEXT.y + 20, "Next Page >", BLK);

        char pg_s[64];
        snprintf(pg_s, sizeof(pg_s), "Page %d / %d  (%d videos)", cur_page + 1, max_pages, num_vids);
        b_text(SF_MONO_13, 274, R_PG_PREV.y + 20, 320, pg_s, BLK);

        if (is_playing) {
            b_rrect(R_BACK_PLAY.x, R_BACK_PLAY.y, R_BACK_PLAY.w, R_BACK_PLAY.h, 1, 2);
            b_text_center(SF_BOLD_13, R_BACK_PLAY.x, R_BACK_PLAY.w, R_BACK_PLAY.y + 20, "> Return to Cinema", WHT);
        }

        b_fill(2, bh - 26, bw - 4, 1, BLK);
        b_text_center(SF_REG_13, 4, bw - 8, bh - 8,
                      "[Arrows] Pick Card   [Return] Watch in Cinema   [Type] Search   [PgUp/PgDn] Page   [Esc] Return to Mac", BLK);
    }

    xo_shm_put(&bl_surf, bl_dpy, bl_win, bl_gc, 0, 0, BL_W, BL_H);
    XFlush(bl_dpy);
}

/* Fast MIT-SHM partial redraws (~1-4ms instead of ~40ms+!) */
static void bili_draw_search_only(void) {
    if (!bl_open || !bl_dpy || !bl_win || !bl_fb || cur_view != VIEW_FEED) return;
    draw_bili_search_box();
    xo_shm_put(&bl_surf, bl_dpy, bl_win, bl_gc, R_SEARCH.x, R_SEARCH.y, R_SEARCH.w, R_SEARCH.h);
    XFlush(bl_dpy);
}

static void bili_draw_card_move(int old_slot, int new_slot) {
    if (!bl_open || !bl_dpy || !bl_win || !bl_fb || cur_view != VIEW_FEED) return;
    if (old_slot >= 0 && old_slot < 6 && cur_page * 6 + old_slot < num_vids) {
        BlRect r = card_rect(old_slot);
        draw_bili_feed_card(old_slot);
        xo_shm_put(&bl_surf, bl_dpy, bl_win, bl_gc, r.x, r.y, r.w + 4, r.h + 4);
    }
    if (new_slot >= 0 && new_slot < 6 && new_slot != old_slot && cur_page * 6 + new_slot < num_vids) {
        BlRect r = card_rect(new_slot);
        draw_bili_feed_card(new_slot);
        xo_shm_put(&bl_surf, bl_dpy, bl_win, bl_gc, r.x, r.y, r.w + 4, r.h + 4);
    }
    XFlush(bl_dpy);
}

/* Partial redraw for Cinema HUD (FPS + scrubber bar only — never re-blit 800x450 video on prog!) */
static void bili_draw_cinema_hud_only(void) {
    if (!bl_open || !bl_dpy || !bl_win || !bl_fb || cur_view != VIEW_CINEMA) return;
    int bw = BL_W - 4;
    /* 1. Top-right FPS / status strip */
    int fx = bw - 340, fy = 42, fw = 326, fh = 26;
    b_fill(fx, fy, fw, fh, WHT);
    char fps_b[64];
    if (is_playing && !opt_audio_only)
        snprintf(fps_b, sizeof(fps_b), "1-Bit Atkinson  |  Slideshow");
    else
        snprintf(fps_b, sizeof(fps_b), "%.60s", status_msg);
    int fw2 = shell_text_width_slot(SF_MONO_13, fps_b);
    b_text(SF_MONO_13, bw - 18 - fw2, 60, 320, fps_b, BLK);
    xo_shm_put(&bl_surf, bl_dpy, bl_win, bl_gc, fx, fy, fw, fh);

    /* 2. Bottom QuickTime scrubber bar */
    int sx = 300, sy = 580, sw = 480, sh = 24;
    b_fill(sx, sy, sw, sh, WHT);
    char t_cur[16], t_dur[16];
    fmt_mmss(cur_sec, t_cur, sizeof(t_cur));
    fmt_mmss(dur_sec, t_dur, sizeof(t_dur));
    b_text(SF_MONO_13, sx, sy + 17, 52, t_cur, BLK);
    int dw = shell_text_width_slot(SF_MONO_13, t_dur);
    b_text(SF_MONO_13, sx + sw - dw, sy + 17, 52, t_dur, BLK);
    int tr_x = sx + 52, tr_w = sw - 108;
    b_stipple(tr_x, sy + 6, tr_w, 14);
    b_rect(tr_x, sy + 6, tr_w, 14, 2, BLK);
    if (dur_sec > 0 && cur_sec > 0) {
        int f = (cur_sec * (tr_w - 4)) / dur_sec;
        if (f > tr_w - 4) f = tr_w - 4;
        if (f > 0) b_fill(tr_x + 2, sy + 8, f, 10, BLK);
    }
    xo_shm_put(&bl_surf, bl_dpy, bl_win, bl_gc, sx, sy, sw, sh);
    XFlush(bl_dpy);
}

/* Partial redraw for a single arriving Feed thumbnail (avoids 6x full-window repaints!) */
static void bili_draw_thumb_only(int slot) {
    if (!bl_open || !bl_dpy || !bl_win || !bl_fb || cur_view != VIEW_FEED) return;
    int idx = cur_page * 6 + slot;
    if (slot < 0 || slot >= 6 || idx >= num_vids || !thumb_valid[slot]) return;
    BiliItem *v = &vids[idx];
    BlRect cr = card_rect(slot);
    int sel = (slot == sel_slot && !search_focus);
    int tx = cr.x + 7, ty = cr.y + 7;
    blit_1bit_thumb(tx, ty, thumb_bits[slot]);
    b_rect(tx, ty, TH_W, TH_H, 1, sel ? WHT : BLK);
    char dstr[16];
    fmt_mmss(v->dur, dstr, sizeof(dstr));
    b_fill(tx + TH_W - 48, ty + TH_H - 20, 44, 16, BLK);
    b_rect(tx + TH_W - 48, ty + TH_H - 20, 44, 16, 1, WHT);
    b_text_center(SF_MONO_13, tx + TH_W - 48, 44, ty + TH_H - 7, dstr, WHT);
    xo_shm_put(&bl_surf, bl_dpy, bl_win, bl_gc, tx, ty, TH_W, TH_H);
    XFlush(bl_dpy);
}

/* --- JSON Helpers --- */
static void b_json_esc(const char *in, char *out, size_t out_sz) {
    size_t o = 0;
    for (const char *p = in; *p && o + 6 < out_sz; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '"')       { out[o++] = '\\'; out[o++] = '"'; }
        else if (c == '\\') { out[o++] = '\\'; out[o++] = '\\'; }
        else if (c >= 0x20) { out[o++] = (char)c; }
    }
    out[o] = '\0';
}

static const char *bj_find(const char *json, const char *key) {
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

static int bj_str(const char *json, const char *key, char *out, size_t out_sz) {
    const char *p = bj_find(json, key);
    if (!p || *p != '"') return 0;
    p++;
    size_t o = 0;
    while (*p && *p != '"' && o + 1 < out_sz) {
        if (*p == '\\' && p[1]) { p++; out[o++] = (*p == 'n') ? ' ' : *p; p++; }
        else out[o++] = *p++;
    }
    out[o] = '\0';
    return 1;
}

static int bj_int(const char *json, const char *key, int fb) {
    const char *p = bj_find(json, key);
    if (!p) return fb;
    if (*p == '-' || isdigit((unsigned char)*p)) return atoi(p);
    return fb;
}

static float bj_float(const char *json, const char *key, float fb) {
    const char *p = bj_find(json, key);
    if (!p) return fb;
    if (*p == '-' || isdigit((unsigned char)*p)) return (float)atof(p);
    return fb;
}

static int bj_bool(const char *json, const char *key, int fb) {
    const char *p = bj_find(json, key);
    if (!p) return fb;
    if (strncmp(p, "true", 4) == 0) return 1;
    if (strncmp(p, "false", 5) == 0) return 0;
    return fb;
}

/* --- Backend Process --- */
static void py_send(const char *line) {
    if (py_in_fd < 0) return;
    ssize_t w = write(py_in_fd, line, strlen(line));
    (void)w;
}

static void py_ensure_started(void) {
    if (py_pid > 0 && py_in_fd >= 0 && py_out_fd >= 0) return;
    if (py_in_fd >= 0) { close(py_in_fd); py_in_fd = -1; }
    if (py_out_fd >= 0) { close(py_out_fd); py_out_fd = -1; }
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
        execl("/usr/bin/python3", "python3", "-u", "/opt/mac/bili-backend.py", (char *)NULL);
        _exit(127);
    }
    close(in_p[0]);
    close(out_p[1]);
    if (p > 0) {
        py_pid = p;
        py_in_fd = in_p[1];
        py_out_fd = out_p[0];
        fcntl(py_out_fd, F_SETFL, O_NONBLOCK);
        py_rx_len = 0;
    } else {
        close(in_p[1]);
        close(out_p[0]);
    }
}

static void parse_videos_array(const char *line) {
    const char *arr = bj_find(line, "items");
    if (!arr || *arr != '[') return;
    num_vids = 0;
    const char *p = arr + 1;
    while (*p && num_vids < MAX_VIDS) {
        while (*p && *p != '{' && *p != ']') p++;
        if (*p != '{') break;
        const char *os = p;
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
        size_t olen = (size_t)(p - os);
        if (olen >= 512) olen = 511;
        char obj[512];
        memcpy(obj, os, olen);
        obj[olen] = '\0';
        BiliItem *v = &vids[num_vids++];
        memset(v, 0, sizeof(*v));
        bj_str(obj, "bvid", v->bvid, sizeof(v->bvid));
        bj_str(obj, "title", v->title, sizeof(v->title));
        bj_str(obj, "up", v->up, sizeof(v->up));
        v->dur = bj_int(obj, "dur", 0);
    }
    cur_page = 0;
    sel_slot = 0;
    memset(thumb_valid, 0, sizeof(thumb_valid));
}

static void parse_danmaku_array(const char *line) {
    const char *arr = bj_find(line, "items");
    if (!arr || *arr != '[') return;
    num_dm = 0;
    const char *p = arr + 1;
    while (*p && num_dm < MAX_DM) {
        while (*p && *p != '{' && *p != ']') p++;
        if (*p != '{') break;
        const char *os = p;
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
        size_t olen = (size_t)(p - os);
        if (olen >= 256) olen = 255;
        char obj[256];
        memcpy(obj, os, olen);
        obj[olen] = '\0';
        DmItem *d = &dm_list[num_dm++];
        d->t = bj_float(obj, "t", 0.0f);
        bj_str(obj, "s", d->text, sizeof(d->text));
    }
}

static void handle_py_line(const char *line) {
    char ev[32] = "";
    if (!bj_str(line, "ev", ev, sizeof(ev))) return;

    if (strcmp(ev, "ready") == 0) {
        bl_logged_in = bj_bool(line, "logged_in", 0);
        bj_str(line, "user", bl_user, sizeof(bl_user));
        if (bl_open) bili_draw();
    } else if (strcmp(ev, "videos") == 0) {
        bj_str(line, "title", list_title, sizeof(list_title));
        parse_videos_array(line);
        if (bl_open) bili_draw();
    } else if (strcmp(ev, "thumb") == 0) {
        int pg = bj_int(line, "page", -1);
        int sl = bj_int(line, "slot", -1);
        char path[128] = "";
        if (pg == cur_page && sl >= 0 && sl < 6 && bj_str(line, "path", path, sizeof(path))) {
            FILE *f = fopen(path, "rb");
            if (f) {
                if (fread(thumb_bits[sl], 1, sizeof(thumb_bits[0]), f) == sizeof(thumb_bits[0]))
                    thumb_valid[sl] = 1;
                fclose(f);
            }
            if (bl_open && cur_view == VIEW_FEED) bili_draw_thumb_only(sl);
        }
    } else if (strcmp(ev, "now") == 0) {
        bj_str(line, "bvid", now_bvid, sizeof(now_bvid));
        bj_str(line, "title", now_title, sizeof(now_title));
        bj_str(line, "up", now_up, sizeof(now_up));
        dur_sec = bj_int(line, "dur", 0);
        opt_audio_only = bj_bool(line, "audio_only", opt_audio_only);
        cur_sec = 0;
        cur_fps = 0.0f;
        num_dm = 0;
        cover_valid = 0;
        last_shm_seq = 0;
        dm_base_sec = 0;
        dm_base_ms = bl_now_ms();
        bj_str(line, "status", status_msg, sizeof(status_msg));
        cur_view = VIEW_CINEMA;
        if (bl_open) bili_draw();
    } else if (strcmp(ev, "cover") == 0) {
        char path[128] = "";
        if (bj_str(line, "path", path, sizeof(path))) {
            FILE *f = fopen(path, "rb");
            if (f) {
                if (fread(cover_bits, 1, sizeof(cover_bits), f) == sizeof(cover_bits)) cover_valid = 1;
                fclose(f);
            }
            if (bl_open && cur_view == VIEW_CINEMA) bili_draw();
        }
    } else if (strcmp(ev, "danmaku") == 0) {
        parse_danmaku_array(line);
        if (bl_open && cur_view == VIEW_CINEMA) bili_draw();
    } else if (strcmp(ev, "prog") == 0) {
        int prev_pa = is_paused, prev_ao = opt_audio_only;
        cur_sec = bj_int(line, "cur", cur_sec);
        int d = bj_int(line, "dur", dur_sec);
        if (d > 0) dur_sec = d;
        cur_fps = bj_float(line, "fps", cur_fps);
        is_paused = bj_bool(line, "paused", is_paused);
        opt_audio_only = bj_bool(line, "audio_only", opt_audio_only);
        dm_base_sec = cur_sec;
        dm_base_ms = bl_now_ms();
        if (bl_open && cur_view == VIEW_CINEMA) {
            if (prev_pa != is_paused || prev_ao != opt_audio_only) bili_draw();
            else bili_draw_cinema_hud_only();
        }
    } else if (strcmp(ev, "state") == 0) {
        is_playing = bj_bool(line, "playing", is_playing);
        is_paused = bj_bool(line, "paused", is_paused);
        opt_audio_only = bj_bool(line, "audio_only", opt_audio_only);
        bj_str(line, "status", status_msg, sizeof(status_msg));
        if (bl_open) bili_draw();
    } else if (strcmp(ev, "status") == 0 || strcmp(ev, "error") == 0) {
        bj_str(line, "msg", status_msg, sizeof(status_msg));
        if (bl_open) bili_draw();
    } else if (strcmp(ev, "qr") == 0) {
        qr_size = bj_int(line, "size", 0);
        bj_str(line, "bits", qr_bits, sizeof(qr_bits));
        bj_str(line, "status", qr_status, sizeof(qr_status));
        if (bl_open) bili_draw();
    } else if (strcmp(ev, "qr_status") == 0) {
        bj_str(line, "status", qr_status, sizeof(qr_status));
        if (bl_open) bili_draw();
    } else if (strcmp(ev, "qr_err") == 0) {
        bj_str(line, "msg", qr_status, sizeof(qr_status));
        if (bl_open) bili_draw();
    } else if (strcmp(ev, "qr_done") == 0) {
        bl_logged_in = 1;
        bj_str(line, "user", bl_user, sizeof(bl_user));
        cur_view = VIEW_FEED;
        cur_tab = 2;
        if (bl_open) bili_draw();
    }
}

static void poll_py(void) {
    if (py_out_fd < 0) return;
    char tmp[4096];
    ssize_t n;
    while ((n = read(py_out_fd, tmp, sizeof(tmp))) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            if (tmp[i] == '\n') {
                py_rx[py_rx_len] = '\0';
                if (py_rx_len > 0) handle_py_line(py_rx);
                py_rx_len = 0;
            } else if (py_rx_len + 1 < (int)sizeof(py_rx)) {
                py_rx[py_rx_len++] = tmp[i];
            }
        }
    }
    if (n == 0) {
        close(py_out_fd); py_out_fd = -1;
        if (py_in_fd >= 0) { close(py_in_fd); py_in_fd = -1; }
        if (py_pid > 0) { waitpid(py_pid, NULL, WNOHANG); py_pid = -1; }
    }
}

static char bl_key_to_ascii(int code, int shift) {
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

static void ensure_feed_thumbs(void) {
    if (num_vids <= 0) return;
    for (int i = 0; i < 6; i++) if (thumb_valid[i]) return;
    char cmd[64];
    snprintf(cmd, sizeof(cmd), "{\"cmd\":\"page\",\"page\":%d}\n", cur_page);
    py_send(cmd);
}

static void goto_page(int pg) {
    int max_p = (num_vids + 5) / 6;
    if (max_p < 1) max_p = 1;
    if (pg < 0) pg = 0;
    if (pg >= max_p) pg = max_p - 1;
    if (pg == cur_page) return;
    cur_page = pg;
    sel_slot = 0;
    memset(thumb_valid, 0, sizeof(thumb_valid));
    char cmd[64];
    snprintf(cmd, sizeof(cmd), "{\"cmd\":\"page\",\"page\":%d}\n", cur_page);
    py_send(cmd);
    bili_draw();
}

static void trigger_search(void) {
    if (search_len <= 0) return;
    py_ensure_started();
    char esc[256], cmd[320];
    b_json_esc(search_buf, esc, sizeof(esc));
    snprintf(cmd, sizeof(cmd), "{\"cmd\":\"search\",\"q\":\"%s\"}\n", esc);
    py_send(cmd);
    cur_view = VIEW_FEED;
    search_focus = 0;
    bili_draw();
}

static void play_slot(int slot) {
    int idx = cur_page * 6 + slot;
    if (num_vids <= 0 || idx < 0 || idx >= num_vids) return;
    py_ensure_started();
    char cmd[64];
    snprintf(cmd, sizeof(cmd), "{\"cmd\":\"play_idx\",\"idx\":%d}\n", idx);
    py_send(cmd);
}

static void switch_tab(int t) {
    cur_view = VIEW_FEED;
    cur_tab = t;
    search_focus = 0;
    py_ensure_started();
    if (t == 0) py_send("{\"cmd\":\"tab\",\"tab\":\"popular\"}\n");
    else if (t == 1) py_send("{\"cmd\":\"tab\",\"tab\":\"ranking\"}\n");
    else if (t == 2) py_send("{\"cmd\":\"tab\",\"tab\":\"feed\"}\n");
    bili_draw();
}

static void open_qr_view(void) {
    cur_view = VIEW_QR;
    qr_size = 0;
    snprintf(qr_status, sizeof(qr_status), "Fetching QR from Bilibili...");
    py_ensure_started();
    py_send("{\"cmd\":\"qr_start\"}\n");
    bili_draw();
}

/* --- Public API --- */
void bili_init(Display *dpy, int scr_num, Window root_win, const MacBiliAPI *api) {
    bl_dpy = dpy;
    bl_scr = scr_num;
    bl_root = root_win;
    if (api) bl_api = *api;
}

void bili_shutdown(void) {
    if (py_in_fd >= 0) { py_send("{\"cmd\":\"quit\"}\n"); close(py_in_fd); py_in_fd = -1; }
    if (py_out_fd >= 0) { close(py_out_fd); py_out_fd = -1; }
    if (py_pid > 0) { kill(py_pid, SIGTERM); waitpid(py_pid, NULL, WNOHANG); py_pid = -1; }
    if (bl_shm) { munmap(bl_shm, sizeof(BiliShmFrame)); bl_shm = NULL; }
}

int bili_is_open(void) { return bl_open; }
int bili_is_playing(void) { return is_playing && !is_paused; }

void bili_get_summary(char *out, size_t out_sz) {
    if (is_playing && !is_paused) snprintf(out, out_sz, "▶ %s", now_title);
    else snprintf(out, out_sz, "1-bit 影院");
}

void bili_open(void) {
    if (bl_open || !bl_dpy) return;
    if (!bl_win) {
        XSetWindowAttributes a;
        a.override_redirect = True;
        a.background_pixel = WhitePixel(bl_dpy, bl_scr);
        a.border_pixel = BlackPixel(bl_dpy, bl_scr);
        a.event_mask = ButtonPressMask | ExposureMask;
        bl_win = XCreateWindow(bl_dpy, bl_root, BL_X, BL_Y, BL_W, BL_H, 0,
            CopyFromParent, InputOutput, CopyFromParent,
            CWOverrideRedirect | CWBackPixel | CWBorderPixel | CWEventMask, &a);
        Cursor cur = XCreateFontCursor(bl_dpy, XC_left_ptr);
        XDefineCursor(bl_dpy, bl_win, cur);
        bl_gc = XCreateGC(bl_dpy, bl_win, 0, NULL);
        if (xo_shm_init(&bl_surf, bl_dpy, bl_scr, BL_W, BL_H)) {
            bl_fb = bl_surf.px;
        }
    }
    bl_open = 1;
    bl_shift = 0;
    if (!is_playing) cur_view = VIEW_FEED;
    last_blink_ms = bl_now_ms();
    if (bl_api.pause_mac) bl_api.pause_mac(1);

    py_ensure_started();
    if (cur_view == VIEW_FEED) ensure_feed_thumbs();

    XMapRaised(bl_dpy, bl_win);
    XGrabKeyboard(bl_dpy, bl_win, True, GrabModeAsync, GrabModeAsync, CurrentTime);
    bili_draw();
}

void bili_close(void) {
    if (!bl_open) return;
    if (cur_view == VIEW_QR) { py_send("{\"cmd\":\"qr_cancel\"}\n"); cur_view = VIEW_FEED; }
    if (!opt_audio_only) {
        py_send("{\"cmd\":\"stop\"}\n");
        is_playing = 0;
        is_paused = 0;
        cur_view = VIEW_FEED;
    } else if (!is_playing) {
        cur_view = VIEW_FEED;
    }
    if (bl_win && bl_dpy) {
        XUngrabKeyboard(bl_dpy, CurrentTime);
        XUnmapWindow(bl_dpy, bl_win);
        XSync(bl_dpy, False);
    }
    bl_open = 0;
    bl_shift = 0;
    if (bl_api.pause_mac) bl_api.pause_mac(0);
}

void bili_toggle(void) {
    if (bl_open) bili_close();
    else bili_open();
}

void bili_play_search(const char *query, int audio_only, int open_ui) {
    if (!query || !query[0]) return;
    py_ensure_started();
    if (audio_only >= 0) opt_audio_only = audio_only ? 1 : 0;
    if (open_ui && !bl_open) bili_open();
    cur_view = VIEW_CINEMA;
    char esc[256], cmd[360];
    b_json_esc(query, esc, sizeof(esc));
    snprintf(cmd, sizeof(cmd), "{\"cmd\":\"play_search\",\"q\":\"%s\",\"audio_only\":%s}\n",
             esc, opt_audio_only ? "true" : "false");
    py_send(cmd);
    if (bl_open) bili_draw();
}

void bili_cmd(const char *cmd) {
    if (!cmd) return;
    py_ensure_started();
    if (strcmp(cmd, "pause") == 0)          py_send("{\"cmd\":\"pause\"}\n");
    else if (strcmp(cmd, "stop") == 0)      py_send("{\"cmd\":\"stop\"}\n");
    else if (strcmp(cmd, "seek_fwd") == 0)  py_send("{\"cmd\":\"seek\",\"delta\":15}\n");
    else if (strcmp(cmd, "seek_back") == 0) py_send("{\"cmd\":\"seek\",\"delta\":-15}\n");
    else if (strcmp(cmd, "danmaku") == 0)   { opt_danmaku = !opt_danmaku; if (bl_open) bili_draw(); }
    else if (strcmp(cmd, "audio") == 0) {
        opt_audio_only = !opt_audio_only;
        py_send(opt_audio_only ? "{\"cmd\":\"audio_only\",\"on\":true}\n" : "{\"cmd\":\"audio_only\",\"on\":false}\n");
        if (bl_open) bili_draw();
    } else if (strcmp(cmd, "qr") == 0) {
        if (!bl_open) bili_open();
        open_qr_view();
    }
}

void bili_on_child_exit(pid_t dead) {
    if (dead > 0 && dead == py_pid) {
        py_pid = -1;
        is_playing = 0;
        is_paused = 0;
        if (bl_open) bili_draw();
    }
}

void bili_tick(uint64_t now_ms) {
    poll_py();
    if (!bl_open) return;

    if (cur_view == VIEW_CINEMA && is_playing && !is_paused && !opt_audio_only) {
        ensure_shm_mapped();
        int dirty = (bl_shm && bl_shm->seq != last_shm_seq);
        if (!dirty && opt_danmaku && num_dm > 0 && now_ms > last_dm_draw_ms && now_ms - last_dm_draw_ms >= 200) {
            last_dm_draw_ms = now_ms;
            dirty = 1;
        }
        if (dirty) {
            draw_cinema_tv(now_ms);
            xo_shm_put(&bl_surf, bl_dpy, bl_win, bl_gc, R_CIN_TV.x, R_CIN_TV.y, R_CIN_TV.w, R_CIN_TV.h);
            XFlush(bl_dpy);
        }
    } else if (cur_view == VIEW_FEED && search_focus && now_ms > last_blink_ms && now_ms - last_blink_ms >= 520) {
        last_blink_ms = now_ms;
        cursor_on = !cursor_on;
        bili_draw_search_only();
    }
}

int bili_handle_xevent(const XEvent *ev) {
    if (!bl_open) return 0;
    if (ev->type == Expose && ev->xexpose.window == bl_win) {
        if (ev->xexpose.count == 0) {
            xo_shm_put(&bl_surf, bl_dpy, bl_win, bl_gc, ev->xexpose.x, ev->xexpose.y,
                       ev->xexpose.width, ev->xexpose.height);
            XFlush(bl_dpy);
        }
        return 1;
    }
    if (ev->type == ButtonPress && ev->xbutton.window == bl_win) {
        int x = ev->xbutton.x, y = ev->xbutton.y;
        if (bl_in(x, y, R_CLOSE)) { bili_close(); return 1; }

        if (cur_view == VIEW_CINEMA) {
            if (bl_in(x, y, R_CIN_BACK)) {
                if (is_playing && !opt_audio_only) py_send("{\"cmd\":\"stop\"}\n");
                cur_view = VIEW_FEED;
                ensure_feed_thumbs();
                bili_draw();
                return 1;
            }
            if (bl_in(x, y, R_CHK_DM))  { opt_danmaku = !opt_danmaku; bili_draw(); return 1; }
            if (bl_in(x, y, R_CHK_AO))  { bili_cmd("audio"); return 1; }
            if (bl_in(x, y, R_QT_REW))  { py_send("{\"cmd\":\"seek\",\"delta\":-15}\n"); return 1; }
            if (bl_in(x, y, R_QT_PLAY)) { py_send("{\"cmd\":\"pause\"}\n"); return 1; }
            if (bl_in(x, y, R_QT_FWD))  { py_send("{\"cmd\":\"seek\",\"delta\":15}\n"); return 1; }
            if (bl_in(x, y, R_QT_STOP)) { py_send("{\"cmd\":\"stop\"}\n"); cur_view = VIEW_FEED; ensure_feed_thumbs(); bili_draw(); return 1; }
            return 1;
        }
        if (cur_view == VIEW_QR) {
            if (bl_in(x, y, R_QR_REF))  { open_qr_view(); return 1; }
            if (bl_in(x, y, R_QR_BACK)) { py_send("{\"cmd\":\"qr_cancel\"}\n"); cur_view = VIEW_FEED; bili_draw(); return 1; }
            return 1;
        }
        /* VIEW_FEED */
        if (bl_in(x, y, R_TAB_0))  { switch_tab(0); return 1; }
        if (bl_in(x, y, R_TAB_1))  { switch_tab(1); return 1; }
        if (bl_in(x, y, R_TAB_2))  { switch_tab(2); return 1; }
        if (bl_in(x, y, R_SEARCH)) {
            if (!search_focus) { search_focus = 1; bili_draw_search_only(); bili_draw_card_move(sel_slot, -1); }
            return 1;
        }
        if (bl_in(x, y, R_BTN_GO)) { trigger_search(); return 1; }
        if (bl_in(x, y, R_BTN_QR)) {
            if (bl_logged_in) py_send("{\"cmd\":\"logout\"}\n");
            else open_qr_view();
            return 1;
        }
        if (bl_in(x, y, R_PG_PREV)) { goto_page(cur_page - 1); return 1; }
        if (bl_in(x, y, R_PG_NEXT)) { goto_page(cur_page + 1); return 1; }
        if (is_playing && bl_in(x, y, R_BACK_PLAY)) { cur_view = VIEW_CINEMA; bili_draw(); return 1; }
        for (int s = 0; s < 6; s++) {
            if (bl_in(x, y, card_rect(s)) && (cur_page * 6 + s) < num_vids) {
                sel_slot = s;
                search_focus = 0;
                play_slot(s);
                return 1;
            }
        }
        return 1;
    }
    return 0;
}

int bili_handle_key(int code, int val) {
    if (!bl_open) return 0;
    if (code == KEY_LEFTSHIFT || code == KEY_RIGHTSHIFT) { bl_shift = (val != 0); return 1; }
    if (val == 0) return 1;

    /* OLPC XO-1 physical bezel: BTN_SOUTH=×(Back/Close), BTN_EAST=✓(Confirm/Play) */
    if (code == KEY_ESC || code == BTN_SOUTH) {
        if (val != 1) return 1;
        if (cur_view == VIEW_QR) { py_send("{\"cmd\":\"qr_cancel\"}\n"); cur_view = VIEW_FEED; bili_draw(); return 1; }
        if (cur_view == VIEW_CINEMA) {
            if (is_playing && !opt_audio_only) py_send("{\"cmd\":\"stop\"}\n");
            cur_view = VIEW_FEED;
            ensure_feed_thumbs();
            bili_draw();
            return 1;
        }
        bili_close();
        return 1;
    }

    if (cur_view == VIEW_CINEMA) {
        if (val != 1) return 1;
        if (code == KEY_SPACE || code == BTN_EAST)  { py_send("{\"cmd\":\"pause\"}\n"); return 1; }
        if (code == KEY_LEFT  || code == BTN_DPAD_LEFT)  { py_send("{\"cmd\":\"seek\",\"delta\":-15}\n"); return 1; }
        if (code == KEY_RIGHT || code == BTN_DPAD_RIGHT) { py_send("{\"cmd\":\"seek\",\"delta\":15}\n"); return 1; }
        if (code == KEY_TAB)  { opt_danmaku = !opt_danmaku; bili_draw(); return 1; }
        if (code == KEY_A)    { bili_cmd("audio"); return 1; }
        return 1;
    }

    if (cur_view == VIEW_FEED) {
        if (!search_focus) {
            if (code == KEY_LEFT  || code == BTN_DPAD_LEFT)  { if (sel_slot > 0) { int o = sel_slot--; bili_draw_card_move(o, sel_slot); } return 1; }
            if (code == KEY_RIGHT || code == BTN_DPAD_RIGHT) { if (sel_slot < 5 && cur_page * 6 + sel_slot + 1 < num_vids) { int o = sel_slot++; bili_draw_card_move(o, sel_slot); } return 1; }
            if (code == KEY_UP    || code == BTN_DPAD_UP)    { if (sel_slot >= 3) { int o = sel_slot; sel_slot -= 3; bili_draw_card_move(o, sel_slot); } return 1; }
            if (code == KEY_DOWN  || code == BTN_DPAD_DOWN)  { if (sel_slot < 3 && cur_page * 6 + sel_slot + 3 < num_vids) { int o = sel_slot; sel_slot += 3; bili_draw_card_move(o, sel_slot); } return 1; }
            if (code == KEY_PAGEUP)   { goto_page(cur_page - 1); return 1; }
            if (code == KEY_PAGEDOWN) { goto_page(cur_page + 1); return 1; }
        }
        if ((code == KEY_ENTER || code == BTN_EAST) && val == 1) {
            if (search_focus && search_len > 0) trigger_search();
            else play_slot(sel_slot);
            return 1;
        }
        if (code == KEY_BACKSPACE) {
            if (search_len > 0) {
                int was_sf = search_focus;
                search_buf[--search_len] = '\0';
                search_focus = 1;
                bili_draw_search_only();
                if (!was_sf) bili_draw_card_move(sel_slot, -1);
            }
            return 1;
        }
        char ch = bl_key_to_ascii(code, bl_shift);
        if (ch && search_len < (int)sizeof(search_buf) - 2) {
            int was_sf = search_focus;
            search_focus = 1;
            search_buf[search_len++] = ch;
            search_buf[search_len] = '\0';
            bili_draw_search_only();
            if (!was_sf) bili_draw_card_move(sel_slot, -1);
        }
    }
    return 1;
}
