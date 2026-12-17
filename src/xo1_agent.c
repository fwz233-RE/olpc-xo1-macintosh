/*
 * xo1_agent.c - Authentic 1984 1-bit Macintosh AI Assistant UI for OLPC XO-1
 *
 * Pure 1984 English 1-bit classic Macintosh Desk Accessory window:
 *   - 100% pure 1-bit monochrome (black/white + 50% stipple + Atkinson aesthetics)
 *   - Authentic 1984 pinstripe title bar, close box, hard drop shadow, stipple scrollbar,
 *     System 1-6 X-checkboxes, Susan Kare Happy Mac icon, ticking 1984 Wristwatch cursor,
 *     and iconic double-ringed Macintosh Default Button.
 *   - XGrabKeyboard isolation so typed text never leaks into Mini vMac behind it.
 *   - Deferred Mac action queue so frozen Mini vMac executes commands cleanly after resume.
 *   - Clean cancellation of in-flight DeepSeek requests on Esc/Close.
 *   - Talks over non-blocking JSON-lines pipes to /opt/mac/mac-agent.py (DeepSeek Flash
 *     + Web Search + ASR + 1984 MacinTalk Vocoder TTS), strictly scoped inside Macintosh.
 */

#define _GNU_SOURCE
#include "xo1_agent.h"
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
#include <sys/wait.h>
#include <sys/stat.h>
#include <linux/input.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/cursorfont.h>

#define AG_W 840
#define AG_H 664
#define AG_X ((1200 - AG_W) / 2)
#define AG_Y ((900  - AG_H) / 2)

#define WHT 0xFFFF
#define BLK 0x0000

/* Font slots shared with xo1_shell.c */
#define SF_REG_13  0
#define SF_REG_15  1
#define SF_BOLD_13 2
#define SF_BOLD_15 3
#define SF_BOLD_18 4
#define SF_BOLD_22 5
#define SF_MONO_13 6
#define SF_MONO_15 7

#define REC_WAV_PATH     "/tmp/mac-agent-rec.wav"
#define MAX_MSGS         48
#define MAX_VLINES       600
#define MAX_PENDING_CMDS 8

typedef struct { int x, y, w, h; } AgRect;
static inline int ag_in(int px, int py, AgRect r) {
    return px >= r.x && px < r.x + r.w && py >= r.y && py < r.y + r.h;
}

enum {
    MSG_USER = 0,
    MSG_MAC,
    MSG_TOOL,
    MSG_ERR
};

typedef struct {
    int kind;
    int from_voice;
    int web_used;
    char *text;
} ChatMsg;

typedef struct {
    int kind;      /* 0=text, 1=header_user, 2=header_mac, 3=tool_pill, 4=err_line, 5=spacer */
    int extra;
    char text[220];
} VisualLine;

typedef struct {
    char action[32];
    char arg[512];
} PendingMacCmd;

/* Voice modes: 0=mac1984 (Keynote MacinTalk DSP), 1=tide (Clean Male), 2=stella (Clean Female) */
static const char *VOICE_IDS[3]    = { "mac1984", "tide", "stella" };
static const char *VOICE_LABELS[3] = { "Voice: Mac 1984", "Voice: Tide", "Voice: Stella" };

/* X11 & Framebuffer */
static Display *ag_dpy = NULL;
static int ag_scr = 0;
static Window ag_root = 0;
static Window ag_win = 0;
static GC ag_gc = 0;
static XoShmBuf ag_surf;
static uint16_t *ag_fb = NULL;
static MacAgentAPI ag_api;

/* UI State */
static int ag_open = 0;
static int ag_has_key = 1;
static char ag_model[48] = "deepseek-flash";
static int opt_web = 1;
static int opt_tts = 1;
static int opt_think = 0;
static int opt_voice_idx = 0; /* Default: Authentic 1984 Macintosh Keynote voice! */

static char inp_buf[256] = "";
static int inp_len = 0;
static int shift_held = 0;
static int ctrl_held = 0;

static ChatMsg msgs[MAX_MSGS];
static int num_msgs = 0;

static VisualLine vlines[MAX_VLINES];
static int num_vlines = 0;
static int scroll_top = 0;
static int auto_scroll = 1;

/* Worker & Audio Subprocesses */
static pid_t py_pid = -1;
static int py_in_fd = -1;
static int py_out_fd = -1;
static char py_rx[32768];
static int py_rx_len = 0;

static pid_t rec_pid = -1;
static uint64_t rec_start_ms = 0;
static int mic_inited = 0;

static pid_t tts_pid = -1;

/* Activity state */
enum {
    ST_IDLE = 0,
    ST_RECORDING,
    ST_ASR,
    ST_THINKING,
    ST_SEARCHING,
    ST_TOOL,
    ST_TTS
};
static int ag_state = ST_IDLE;
static char ag_status_txt[160] = "";
static uint64_t ag_last_anim_ms = 0;
static int ag_anim_frame = 0;
static int ag_cursor_on = 1;
static uint64_t ag_last_blink_ms = 0;

/* Deferred Mac commands executed cleanly AFTER window unmaps & Mini vMac resumes */
static PendingMacCmd pending_cmds[MAX_PENDING_CMDS];
static int num_pending_cmds = 0;
static int pending_close_camera = 0;

/* --- Layout Rects --- */
static const AgRect R_CLOSE    = {  12,   5,  28, 28 };
static const AgRect R_CHK_WEB  = {  16,  42, 128, 26 };
static const AgRect R_CHK_TTS  = { 150,  42, 130, 26 };
static const AgRect R_CHK_THK  = { 286,  42, 124, 26 };
static const AgRect R_VOICE    = { 422,  42, 158, 26 };
static const AgRect R_CLEAR    = { 736,  42,  82, 26 };

static const AgRect R_VIEW     = {  14,  78, 782, 462 };
static const AgRect R_SB_UP    = { 796,  78,  24,  24 };
static const AgRect R_SB_DN    = { 796, 516,  24,  24 };
static const AgRect R_SB_SHAFT = { 796, 102,  24, 414 };

static const AgRect R_INPUT    = {  14, 582, 536,  40 };
static const AgRect R_BTN_MIC  = { 560, 582, 134,  40 };
static const AgRect R_BTN_SEND = { 704, 578, 118,  48 };

/* --- 1-bit Drawing Primitives (Pure 0x0000 / 0xFFFF) --- */
static inline void p_set(int x, int y, uint16_t c) {
    if ((unsigned)x < AG_W && (unsigned)y < AG_H) ag_fb[y * AG_W + x] = c;
}

static void p_fill(int x, int y, int w, int h, uint16_t c) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > AG_W) w = AG_W - x;
    if (y + h > AG_H) h = AG_H - y;
    if (w <= 0 || h <= 0) return;
    for (int j = y; j < y + h; j++) {
        uint16_t *row = ag_fb + j * AG_W + x;
        for (int i = 0; i < w; i++) row[i] = c;
    }
}

static void p_stipple(int x, int y, int w, int h) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > AG_W) w = AG_W - x;
    if (y + h > AG_H) h = AG_H - y;
    if (w <= 0 || h <= 0) return;
    for (int j = y; j < y + h; j++) {
        uint16_t *row = ag_fb + j * AG_W;
        for (int i = x; i < x + w; i++) row[i] = ((i ^ j) & 1) ? BLK : WHT;
    }
}

static uint64_t ag_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static void p_dim_stipple(int x, int y, int w, int h) {
    /* Authentic 1984 QuickDraw 50% stipple mask -> crisp dimmed placeholder text */
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > AG_W) w = AG_W - x;
    if (y + h > AG_H) h = AG_H - y;
    for (int j = y; j < y + h; j++) {
        uint16_t *row = ag_fb + j * AG_W;
        for (int i = x; i < x + w; i++) {
            if ((i ^ j) & 1) row[i] = WHT;
        }
    }
}

static void p_rect(int x, int y, int w, int h, int t, uint16_t c) {
    p_fill(x, y, w, t, c);
    p_fill(x, y + h - t, w, t, c);
    p_fill(x, y, t, h, c);
    p_fill(x + w - t, y, t, h, c);
}

static void p_rrect_1bit(int x, int y, int w, int h, int fill_blk, int border_t) {
    uint16_t bg = fill_blk ? BLK : WHT;
    p_fill(x + 2, y + 2, w - 4, h - 4, bg);
    p_rect(x, y, w, h, border_t, BLK);
    p_fill(x, y, 2, 2, WHT);
    p_fill(x + w - 2, y, 2, 2, WHT);
    p_fill(x, y + h - 2, 2, 2, WHT);
    p_fill(x + w - 2, y + h - 2, 2, 2, WHT);
    p_fill(x + 1, y + 1, 2, 2, BLK);
    p_fill(x + w - 3, y + 1, 2, 2, BLK);
    p_fill(x + 1, y + h - 3, 2, 2, BLK);
    p_fill(x + w - 3, y + h - 3, 2, 2, BLK);
}

static void p_text(int slot, int x, int baseline_y, int max_w, const char *s, uint16_t col) {
    shell_draw_text_1bit_slot(ag_fb, AG_W, AG_H, slot, x, baseline_y, max_w, s, col);
}

static void p_text_center(int slot, int rx, int rw, int baseline_y, const char *s, uint16_t col) {
    int tw = shell_text_width_slot(slot, s);
    int tx = rx + (rw - tw) / 2;
    if (tx < rx + 2) tx = rx + 2;
    p_text(slot, tx, baseline_y, rw - 4, s, col);
}

/* --- Hand-crafted 1984 Susan Kare-style 1-bit Pixel Icons --- */
static const uint16_t ICON_HAPPY_MAC[16] = {
    0x3FFC, 0x4002, 0x5FFA, 0x500A, 0x524A, 0x500A, 0x508A, 0x524A,
    0x518A, 0x5FFA, 0x4002, 0x441E, 0x4002, 0x3FFC, 0x2004, 0x3FFC,
};

static const uint16_t ICON_MIC[16] = {
    0x03C0, 0x07E0, 0x0660, 0x07E0, 0x0660, 0x07E0, 0x07E0, 0x03C0,
    0x1818, 0x1818, 0x0C30, 0x07E0, 0x0180, 0x0180, 0x07E0, 0x0000,
};

static const uint16_t ICON_WATCH[16] = {
    0x07E0, 0x07E0, 0x0FF0, 0x1818, 0x300C, 0x6006, 0x6007, 0x6007,
    0x6006, 0x300C, 0x1818, 0x0FF0, 0x07E0, 0x07E0, 0x0000, 0x0000,
};

static void draw_bitmap16(int x, int y, const uint16_t rows[16], int scale, uint16_t col) {
    for (int r = 0; r < 16; r++) {
        uint16_t bits = rows[r];
        for (int c = 0; c < 16; c++) {
            if (bits & (0x8000 >> c)) {
                p_fill(x + c * scale, y + r * scale, scale, scale, col);
            }
        }
    }
}

static void draw_watch_anim(int x, int y, int frame) {
    draw_bitmap16(x, y, ICON_WATCH, 1, BLK);
    int cx = x + 7, cy = y + 7;
    static const int dx[8] = { 0, 2, 3, 2, 0, -2, -3, -2 };
    static const int dy[8] = { -3, -2, 0, 2, 3, 2, 0, -2 };
    int f = frame & 7;
    p_fill(cx, cy, 2, 2, BLK);
    p_fill(cx + dx[f] / 2, cy + dy[f] / 2, 2, 2, BLK);
    p_fill(cx + dx[f], cy + dy[f], 2, 2, BLK);
}

static void draw_speaker_anim(int x, int y, int frame) {
    p_fill(x + 1, y + 5, 3, 6, BLK);
    for (int i = 0; i < 4; i++) p_fill(x + 4 + i, y + 5 - i, 1, 6 + i * 2, BLK);
    int w = (frame % 3) + 1;
    if (w >= 1) p_fill(x + 10, y + 5, 1, 6, BLK);
    if (w >= 2) p_fill(x + 12, y + 3, 1, 10, BLK);
    if (w >= 3) p_fill(x + 14, y + 1, 1, 14, BLK);
}

static void draw_checkbox(AgRect r, const char *label, int checked) {
    int bx = r.x + 2;
    int by = r.y + 6;
    p_fill(bx, by, 14, 14, WHT);
    p_rect(bx, by, 14, 14, 2, BLK);
    if (checked) {
        for (int i = 2; i < 12; i++) {
            p_fill(bx + i, by + i, 2, 1, BLK);
            p_fill(bx + 12 - i, by + i, 2, 1, BLK);
        }
    }
    p_text(SF_BOLD_13, bx + 20, r.y + 18, r.w - 22, label, BLK);
}

/* --- Message & Wrapping Engine --- */
static void clear_messages(void) {
    for (int i = 0; i < num_msgs; i++) {
        free(msgs[i].text);
        msgs[i].text = NULL;
    }
    num_msgs = 0;
    num_vlines = 0;
    scroll_top = 0;
    auto_scroll = 1;
}

static void rebuild_vlines(void) {
    num_vlines = 0;
    int max_px = R_VIEW.w - 34;

    for (int i = 0; i < num_msgs && num_vlines < MAX_VLINES - 4; i++) {
        ChatMsg *m = &msgs[i];
        if (m->kind == MSG_USER) {
            VisualLine *h = &vlines[num_vlines++];
            h->kind = 1;
            h->extra = m->from_voice;
            snprintf(h->text, sizeof(h->text), "%s", m->from_voice ? "YOU (VOICE)" : "YOU");
        } else if (m->kind == MSG_MAC) {
            VisualLine *h = &vlines[num_vlines++];
            h->kind = 2;
            h->extra = m->web_used;
            snprintf(h->text, sizeof(h->text), "%s", m->web_used ? "MACINTOSH - WEB" : "MACINTOSH");
        } else if (m->kind == MSG_TOOL) {
            VisualLine *vl = &vlines[num_vlines++];
            vl->kind = 3;
            vl->extra = 0;
            snprintf(vl->text, sizeof(vl->text), "%s", m->text ? m->text : "");
            continue;
        } else if (m->kind == MSG_ERR) {
            VisualLine *vl = &vlines[num_vlines++];
            vl->kind = 4;
            vl->extra = 0;
            snprintf(vl->text, sizeof(vl->text), "%s", m->text ? m->text : "");
            continue;
        }

        const char *p = m->text ? m->text : "";
        int slot = SF_REG_15;
        while (*p && num_vlines < MAX_VLINES - 2) {
            if (*p == '\n') {
                VisualLine *vl = &vlines[num_vlines++];
                vl->kind = 0;
                vl->text[0] = '\0';
                p++;
                continue;
            }
            const char *line_start = p;
            const char *last_space = NULL;
            int w = 0;
            while (*p && *p != '\n') {
                const char *prev = p;
                int adv = shell_next_utf8_adv(slot, &p);
                if (w + adv > max_px && prev > line_start) {
                    if (last_space && last_space > line_start && (prev - last_space) < 28) {
                        p = last_space + 1;
                    } else {
                        p = prev;
                    }
                    break;
                }
                w += adv;
                if (*prev == ' ') last_space = prev;
                if ((size_t)(p - line_start) >= sizeof(vlines[0].text) - 8) break;
            }
            const char *line_end = p;
            if (line_end > line_start && line_end[-1] == ' ' && last_space == line_end - 1) {
                line_end--;
            }
            VisualLine *vl = &vlines[num_vlines++];
            vl->kind = 0;
            vl->extra = 0;
            size_t len = (size_t)(line_end - line_start);
            if (len >= sizeof(vl->text)) len = sizeof(vl->text) - 1;
            memcpy(vl->text, line_start, len);
            vl->text[len] = '\0';
            if (*p == '\n') p++;
        }

        if (num_vlines < MAX_VLINES) {
            VisualLine *sp = &vlines[num_vlines++];
            sp->kind = 5;
            sp->text[0] = '\0';
        }
    }

    int vis_rows = (R_VIEW.h - 20) / 24;
    if (auto_scroll) {
        scroll_top = (num_vlines > vis_rows) ? (num_vlines - vis_rows) : 0;
    } else {
        int max_top = (num_vlines > vis_rows) ? (num_vlines - vis_rows) : 0;
        if (scroll_top > max_top) scroll_top = max_top;
        if (scroll_top < 0) scroll_top = 0;
    }
}

static void add_msg(int kind, const char *text, int from_voice, int web_used) {
    if (!text) return;
    if (num_msgs >= MAX_MSGS) {
        free(msgs[0].text);
        memmove(&msgs[0], &msgs[1], (MAX_MSGS - 1) * sizeof(ChatMsg));
        num_msgs = MAX_MSGS - 1;
    }
    ChatMsg *m = &msgs[num_msgs++];
    m->kind = kind;
    m->from_voice = from_voice;
    m->web_used = web_used;
    m->text = strdup(text);
    auto_scroll = 1;
    rebuild_vlines();
}

static void draw_agent_view(void) {
    /* === Main Chat Viewport + Classic 1984 Scrollbar === */
    p_fill(R_VIEW.x, R_VIEW.y, R_VIEW.w, R_VIEW.h, WHT);
    p_rect(R_VIEW.x, R_VIEW.y, R_VIEW.w, R_VIEW.h, 2, BLK);

    p_stipple(R_SB_SHAFT.x, R_SB_SHAFT.y, R_SB_SHAFT.w, R_SB_SHAFT.h);
    p_rect(R_SB_UP.x, R_SB_UP.y, R_SB_UP.w, R_VIEW.h, 2, BLK);
    p_fill(R_SB_UP.x + 2, R_SB_UP.y + 2, R_SB_UP.w - 4, R_SB_UP.h - 4, WHT);
    p_fill(R_SB_UP.x, R_SB_UP.y + R_SB_UP.h - 2, R_SB_UP.w, 2, BLK);
    for (int k = 0; k < 6; k++)
        p_fill(R_SB_UP.x + 12 - k, R_SB_UP.y + 8 + k, k * 2 + 1, 1, BLK);
    p_fill(R_SB_DN.x + 2, R_SB_DN.y + 2, R_SB_DN.w - 4, R_SB_DN.h - 4, WHT);
    p_fill(R_SB_DN.x, R_SB_DN.y, R_SB_DN.w, 2, BLK);
    for (int k = 0; k < 6; k++)
        p_fill(R_SB_DN.x + 12 - k, R_SB_DN.y + 15 - k, k * 2 + 1, 1, BLK);

    int vis_rows = (R_VIEW.h - 20) / 24;
    if (num_vlines > vis_rows) {
        int track_h = R_SB_SHAFT.h - 4;
        int thumb_h = (vis_rows * track_h) / num_vlines;
        if (thumb_h < 28) thumb_h = 28;
        if (thumb_h > track_h) thumb_h = track_h;
        int max_top = num_vlines - vis_rows;
        int ty = R_SB_SHAFT.y + 2 + (scroll_top * (track_h - thumb_h)) / (max_top > 0 ? max_top : 1);
        p_fill(R_SB_SHAFT.x + 2, ty, R_SB_SHAFT.w - 4, thumb_h, WHT);
        p_rect(R_SB_SHAFT.x + 2, ty, R_SB_SHAFT.w - 4, thumb_h, 2, BLK);
    }

    if (num_msgs == 0) {
        /* Authentic January 24, 1984 Macintosh Keynote Welcome Card */
        int cx = R_VIEW.x + R_VIEW.w / 2;
        draw_bitmap16(cx - 24, R_VIEW.y + 38, ICON_HAPPY_MAC, 3, BLK);
        p_text_center(SF_BOLD_22, R_VIEW.x, R_VIEW.w, R_VIEW.y + 122, "Hello. I am Macintosh.", BLK);
        p_text_center(SF_BOLD_15, R_VIEW.x, R_VIEW.w, R_VIEW.y + 154,
                      "It sure is great to get out of that bag.", BLK);

        p_stipple(R_VIEW.x + 130, R_VIEW.y + 176, R_VIEW.w - 260, 2);

        if (!ag_has_key) {
            int ax = R_VIEW.x + 90, ay = R_VIEW.y + 204, aw = R_VIEW.w - 180, ah = 134;
            p_fill(ax + 3, ay + 3, aw, ah, BLK);
            p_fill(ax, ay, aw, ah, WHT);
            p_rect(ax, ay, aw, ah, 2, BLK);
            p_rect(ax + 4, ay + 4, aw - 8, ah - 8, 1, BLK);
            p_text_center(SF_BOLD_18, ax, aw, ay + 44, "DeepSeek API Key Not Found", BLK);
            p_text_center(SF_MONO_15, ax, aw, ay + 80, "/opt/mac/deepseek.key", BLK);
            p_text_center(SF_REG_13,  ax, aw, ay + 110, "Save your key there to enable Voice, Web & Mac Assistant.", BLK);
        } else {
            int bx0 = R_VIEW.x + 86, by0 = R_VIEW.y + 202, bw0 = R_VIEW.w - 172, bh0 = 192;
            p_fill(bx0 + 3, by0 + 3, bw0, bh0, BLK);
            p_fill(bx0, by0, bw0, bh0, WHT);
            p_rect(bx0, by0, bw0, bh0, 2, BLK);
            p_text(SF_BOLD_15, bx0 + 24, by0 + 36, bw0 - 48, "* Press [Tab] or click [Speak]  - Talk via built-in mic", BLK);
            p_text(SF_BOLD_15, bx0 + 24, by0 + 70, bw0 - 48, "* Type & press [Return]  - Chat or search the live web", BLK);
            p_text(SF_BOLD_15, bx0 + 24, by0 + 104, bw0 - 48, "* Open disks, write MacWrite notes, draw MacPaint art", BLK);
            p_text(SF_BOLD_15, bx0 + 24, by0 + 138, bw0 - 48, "* Press [Esc] anytime to return to Macintosh Desktop", BLK);
            p_text(SF_MONO_13, bx0 + 24, by0 + 172, bw0 - 48, "DeepSeek Flash  |  1984 MacinTalk Voice  |  ASR + Web", BLK);
        }
    } else {
        int y = R_VIEW.y + 26;
        for (int i = scroll_top; i < num_vlines && y < R_VIEW.y + R_VIEW.h - 6; i++) {
            VisualLine *vl = &vlines[i];
            if (vl->kind == 1) {
                int pw = shell_text_width_slot(SF_BOLD_13, vl->text) + 18;
                p_fill(R_VIEW.x + 14, y - 16, pw, 20, BLK);
                p_text(SF_BOLD_13, R_VIEW.x + 23, y - 1, pw - 10, vl->text, WHT);
            } else if (vl->kind == 2) {
                draw_bitmap16(R_VIEW.x + 14, y - 15, ICON_HAPPY_MAC, 1, BLK);
                p_text(SF_BOLD_13, R_VIEW.x + 36, y - 1, 320, vl->text, BLK);
            } else if (vl->kind == 3) {
                int tw2 = shell_text_width_slot(SF_BOLD_13, vl->text) + 32;
                if (tw2 > R_VIEW.w - 32) tw2 = R_VIEW.w - 32;
                p_stipple(R_VIEW.x + 14, y - 16, tw2, 20);
                p_fill(R_VIEW.x + 16, y - 14, tw2 - 4, 16, WHT);
                p_rect(R_VIEW.x + 14, y - 16, tw2, 20, 1, BLK);
                char tb[230];
                snprintf(tb, sizeof(tb), "> %s", vl->text);
                p_text(SF_BOLD_13, R_VIEW.x + 22, y - 1, tw2 - 14, tb, BLK);
            } else if (vl->kind == 4) {
                p_rect(R_VIEW.x + 14, y - 16, R_VIEW.w - 32, 20, 1, BLK);
                char eb[230];
                snprintf(eb, sizeof(eb), "[!] %s", vl->text);
                p_text(SF_BOLD_13, R_VIEW.x + 22, y - 1, R_VIEW.w - 46, eb, BLK);
            } else if (vl->kind == 0) {
                p_text(SF_REG_15, R_VIEW.x + 18, y, R_VIEW.w - 36, vl->text, BLK);
            } else if (vl->kind == 5) {
                p_stipple(R_VIEW.x + 18, y - 10, R_VIEW.w - 40, 1);
                y -= 10;
            }
            y += 24;
        }
    }
}

static void draw_agent_status(void) {
    int bw = AG_W - 4, sy = 548;
    p_fill(14, sy, bw - 28, 26, WHT);
    if (ag_state == ST_RECORDING) {
        p_fill(14, sy, bw - 28, 26, BLK);
        draw_bitmap16(22, sy + 5, ICON_MIC, 1, WHT);
        p_text(SF_BOLD_15, 46, sy + 19, 580, ag_status_txt, WHT);
        int bars = 4 + ((ag_anim_frame * 3) % 8);
        for (int k = 0; k < 12; k++) {
            int bh2 = (k < bars) ? (6 + ((k * 3 + ag_anim_frame) % 10)) : 2;
            p_fill(bw - 120 + k * 7, sy + 20 - bh2, 4, bh2, WHT);
        }
    } else if (ag_state == ST_ASR || ag_state == ST_THINKING || ag_state == ST_SEARCHING || ag_state == ST_TOOL || ag_state == ST_TTS) {
        p_rect(14, sy, bw - 28, 26, 1, BLK);
        draw_watch_anim(22, sy + 5, ag_anim_frame);
        p_text(SF_BOLD_13, 46, sy + 18, bw - 80, ag_status_txt, BLK);
    } else if (tts_pid > 0) {
        p_rect(14, sy, bw - 28, 26, 1, BLK);
        draw_speaker_anim(22, sy + 5, ag_anim_frame);
        p_text(SF_BOLD_13, 46, sy + 18, bw - 80,
               "Speaking...  Press [Space] or [Esc] to stop.", BLK);
    } else if (num_pending_cmds > 0) {
        p_rect(14, sy, bw - 28, 26, 1, BLK);
        char qbuf[160];
        snprintf(qbuf, sizeof(qbuf), "%d Macintosh action%s ready - press [Esc] to run on desktop.",
                 num_pending_cmds, num_pending_cmds > 1 ? "s" : "");
        p_text(SF_BOLD_13, 22, sy + 18, bw - 44, qbuf, BLK);
    } else if (ag_status_txt[0]) {
        p_text(SF_REG_13, 18, sy + 18, bw - 36, ag_status_txt, BLK);
    } else {
        char info[140];
        snprintf(info, sizeof(info), "Ready  |  Model: %s  |  Press [Tab] to speak or type below", ag_model);
        p_text(SF_REG_13, 18, sy + 18, bw - 36, info, BLK);
    }
}

static void draw_agent_input(void) {
    p_fill(R_INPUT.x, R_INPUT.y, R_INPUT.w, R_INPUT.h, WHT);
    p_rect(R_INPUT.x, R_INPUT.y, R_INPUT.w, R_INPUT.h, 2, BLK);
    p_text(SF_BOLD_18, R_INPUT.x + 10, R_INPUT.y + 27, 20, ">", BLK);
    if (inp_len == 0) {
        p_text(SF_REG_15, R_INPUT.x + 34, R_INPUT.y + 26, R_INPUT.w - 46,
               "Ask Macintosh anything, or press [Tab] to speak...", BLK);
        p_dim_stipple(R_INPUT.x + 32, R_INPUT.y + 6, R_INPUT.w - 40, R_INPUT.h - 12);
        if (ag_cursor_on) p_fill(R_INPUT.x + 28, R_INPUT.y + 10, 2, 20, BLK);
    } else {
        const char *vis = inp_buf;
        while (*vis && shell_text_width_slot(SF_MONO_15, vis) > R_INPUT.w - 52) vis++;
        p_text(SF_MONO_15, R_INPUT.x + 30, R_INPUT.y + 26, R_INPUT.w - 46, vis, BLK);
        if (ag_cursor_on) {
            int cx = R_INPUT.x + 30 + shell_text_width_slot(SF_MONO_15, vis) + 2;
            if (cx < R_INPUT.x + R_INPUT.w - 10) p_fill(cx, R_INPUT.y + 10, 8, 20, BLK);
        }
    }
}

/* --- Main 1984 1-bit Window Renderer --- */
static void agent_draw(void) {
    if (!ag_open || !ag_dpy || !ag_win || !ag_fb) return;

    p_stipple(0, 0, AG_W, AG_H);
    p_fill(4, 4, AG_W - 4, AG_H - 4, BLK);
    int bw = AG_W - 4, bh = AG_H - 4;
    p_fill(0, 0, bw, bh, WHT);
    p_rect(0, 0, bw, bh, 2, BLK);

    /* === 1984 Classic Pinstripe Title Bar (y=0..36) === */
    p_fill(0, 35, bw, 2, BLK);
    for (int py = 6; py <= 28; py += 4) {
        p_fill(6, py, bw - 12, 2, BLK);
    }
    /* Close Box (left) */
    p_fill(14, 7, 22, 22, WHT);
    p_rect(16, 9, 18, 18, 2, BLK);

    /* Centered Title Knockout with 16x16 Happy Mac */
    const char *title = "Macintosh Assistant";
    int tw = shell_text_width_slot(SF_BOLD_18, title);
    int box_w = tw + 46;
    int bx = (bw - box_w) / 2;
    p_fill(bx, 4, box_w, 29, WHT);
    draw_bitmap16(bx + 10, 10, ICON_HAPPY_MAC, 1, BLK);
    p_text(SF_BOLD_18, bx + 32, 25, tw + 8, title, BLK);

    /* === Toolbar (y=37..72) === */
    p_fill(2, 72, bw - 4, 1, BLK);
    draw_checkbox(R_CHK_WEB, "Web Search", opt_web);
    draw_checkbox(R_CHK_TTS, "Speak (TTS)", opt_tts);
    draw_checkbox(R_CHK_THK, "Deep Think", opt_think);

    p_rrect_1bit(R_VOICE.x, R_VOICE.y, R_VOICE.w, R_VOICE.h, 0, 1);
    p_text_center(SF_BOLD_13, R_VOICE.x, R_VOICE.w, R_VOICE.y + 18,
                  VOICE_LABELS[opt_voice_idx % 3], BLK);

    p_rrect_1bit(R_CLEAR.x, R_CLEAR.y, R_CLEAR.w, R_CLEAR.h, 0, 1);
    p_text_center(SF_BOLD_13, R_CLEAR.x, R_CLEAR.w, R_CLEAR.y + 18, "Clear", BLK);

    draw_agent_view();
    draw_agent_status();
    draw_agent_input();

    int rec_on = (ag_state == ST_RECORDING);
    p_rrect_1bit(R_BTN_MIC.x, R_BTN_MIC.y, R_BTN_MIC.w, R_BTN_MIC.h, rec_on, 2);
    draw_bitmap16(R_BTN_MIC.x + 12, R_BTN_MIC.y + 12, ICON_MIC, 1, rec_on ? WHT : BLK);
    p_text(SF_BOLD_15, R_BTN_MIC.x + 34, R_BTN_MIC.y + 26, R_BTN_MIC.w - 40,
           rec_on ? "Stop" : "Speak", rec_on ? WHT : BLK);

    /* Authentic 1984 Macintosh Default Button */
    p_rrect_1bit(R_BTN_SEND.x, R_BTN_SEND.y, R_BTN_SEND.w, R_BTN_SEND.h, 0, 3);
    p_rrect_1bit(R_BTN_SEND.x + 5, R_BTN_SEND.y + 5, R_BTN_SEND.w - 10, R_BTN_SEND.h - 10, 0, 1);
    p_text_center(SF_BOLD_15, R_BTN_SEND.x + 5, R_BTN_SEND.w - 10, R_BTN_SEND.y + 29, "Send", BLK);

    /* === Footer (Accurate XO-1 Shortcuts) === */
    p_fill(2, bh - 26, bw - 4, 1, BLK);
    p_text_center(SF_REG_13, 4, bw - 8, bh - 8,
                  "[Tab] Speak   [Return] Send   [Up/Down] Scroll   [Ctrl+W] Web   [Ctrl+T] TTS   [Esc] Return to Mac", BLK);

    xo_shm_put(&ag_surf, ag_dpy, ag_win, ag_gc, 0, 0, AG_W, AG_H);
    XFlush(ag_dpy);
}

/* Fast MIT-SHM partial redraws (~1ms for typing, blinking cursor, animations, scrolling!) */
static void agent_draw_input_only(void) {
    if (!ag_open || !ag_dpy || !ag_win || !ag_fb) return;
    draw_agent_input();
    xo_shm_put(&ag_surf, ag_dpy, ag_win, ag_gc, R_INPUT.x, R_INPUT.y, R_INPUT.w, R_INPUT.h);
    XFlush(ag_dpy);
}

static void agent_draw_status_only(void) {
    if (!ag_open || !ag_dpy || !ag_win || !ag_fb) return;
    draw_agent_status();
    xo_shm_put(&ag_surf, ag_dpy, ag_win, ag_gc, 14, 548, AG_W - 32, 26);
    XFlush(ag_dpy);
}

static void agent_draw_view_only(void) {
    if (!ag_open || !ag_dpy || !ag_win || !ag_fb) return;
    draw_agent_view();
    xo_shm_put(&ag_surf, ag_dpy, ag_win, ag_gc, R_VIEW.x, R_VIEW.y, (R_SB_UP.x + R_SB_UP.w) - R_VIEW.x, R_VIEW.h);
    XFlush(ag_dpy);
}

/* --- Audio Helpers (TTS & ASR Recording) --- */
static void stop_tts(void) {
    if (tts_pid > 0) {
        kill(tts_pid, SIGTERM);
        for (int i = 0; i < 10; i++) {
            if (waitpid(tts_pid, NULL, WNOHANG) == tts_pid) break;
            usleep(10000);
        }
        waitpid(tts_pid, NULL, WNOHANG);
        tts_pid = -1;
    }
}

static void play_tts_wav(const char *wav_path) {
    stop_tts();
    if (!wav_path || !wav_path[0]) return;
    pid_t p = fork();
    if (p == 0) {
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, 0); dup2(dn, 1); dup2(dn, 2); close(dn); }
        execlp("aplay", "aplay", "-q", wav_path, (char *)NULL);
        _exit(127);
    }
    if (p > 0) tts_pid = p;
}

static void init_xo1_mic(void) {
    /* OLPC XO-1 AD1888 driver resets 'MIC Bias Enable' to off when arecord closes!
     * Always re-arm Mic1 + MIC Bias + Boost before every single recording. */
    (void)mic_inited;
    mic_inited = 1;
    int r = system("amixer -q sset 'DC Mode Enable' off 2>/dev/null; "
                   "amixer -q sset 'Mic Select' Mic1 2>/dev/null; "
                   "amixer -q sset 'MIC Bias Enable' on 2>/dev/null; "
                   "amixer -q sset 'Mic Boost (+20dB)' on 2>/dev/null; "
                   "amixer -q sset 'Mic' cap 2>/dev/null; "
                   "amixer -q sset 'Capture' 90% cap 2>/dev/null");
    (void)r;
}

/* --- Python Worker Process & JSON Helpers --- */
static void json_escape(const char *in, char *out, size_t out_sz) {
    size_t o = 0;
    for (const char *p = in; *p && o + 6 < out_sz; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '"')       { out[o++] = '\\'; out[o++] = '"'; }
        else if (c == '\\') { out[o++] = '\\'; out[o++] = '\\'; }
        else if (c == '\n') { out[o++] = '\\'; out[o++] = 'n'; }
        else if (c == '\r') { out[o++] = '\\'; out[o++] = 'r'; }
        else if (c == '\t') { out[o++] = '\\'; out[o++] = 't'; }
        else if (c >= 0x20) { out[o++] = (char)c; }
    }
    out[o] = '\0';
}

/* Strict top-level JSON field search: skips over string contents when scanning keys */
static const char *json_find_key(const char *json, const char *key) {
    size_t klen = strlen(key);
    const char *p = json;
    while (*p) {
        if (*p != '"') { p++; continue; }
        const char *ks = p + 1;
        p++;
        while (*p && *p != '"') {
            if (*p == '\\' && p[1]) p += 2;
            else p++;
        }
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

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static size_t append_utf8(char *out, size_t o, size_t out_sz, uint32_t cp) {
    if (cp < 0x80) {
        if (o + 1 < out_sz) out[o++] = (char)cp;
    } else if (cp < 0x800) {
        if (o + 2 < out_sz) {
            out[o++] = (char)(0xC0 | (cp >> 6));
            out[o++] = (char)(0x80 | (cp & 0x3F));
        }
    } else if (cp < 0x10000) {
        if (o + 3 < out_sz) {
            out[o++] = (char)(0xE0 | (cp >> 12));
            out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (cp & 0x3F));
        }
    } else if (cp <= 0x10FFFF) {
        if (o + 4 < out_sz) {
            out[o++] = (char)(0xF0 | (cp >> 18));
            out[o++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    return o;
}

static int json_get_str(const char *json, const char *key, char *out, size_t out_sz) {
    const char *p = json_find_key(json, key);
    if (!p || *p != '"') return 0;
    p++;
    size_t o = 0;
    while (*p && *p != '"' && o + 1 < out_sz) {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'n') { out[o++] = '\n'; p++; }
            else if (*p == 'r') { out[o++] = '\r'; p++; }
            else if (*p == 't') { out[o++] = '\t'; p++; }
            else if (*p == 'u' && p[1] && p[2] && p[3] && p[4]) {
                int h0 = hex_val(p[1]), h1 = hex_val(p[2]), h2 = hex_val(p[3]), h3 = hex_val(p[4]);
                if (h0 >= 0 && h1 >= 0 && h2 >= 0 && h3 >= 0) {
                    uint32_t cp = (uint32_t)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                    p += 5;
                    if (cp >= 0xD800 && cp <= 0xDBFF && p[0] == '\\' && p[1] == 'u' &&
                        p[2] && p[3] && p[4] && p[5]) {
                        int l0 = hex_val(p[2]), l1 = hex_val(p[3]), l2 = hex_val(p[4]), l3 = hex_val(p[5]);
                        if (l0 >= 0 && l1 >= 0 && l2 >= 0 && l3 >= 0) {
                            uint32_t lo = (uint32_t)((l0 << 12) | (l1 << 8) | (l2 << 4) | l3);
                            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                                cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                                p += 6;
                            }
                        }
                    }
                    o = append_utf8(out, o, out_sz, cp);
                } else {
                    out[o++] = *p++;
                }
            } else {
                out[o++] = *p++;
            }
        } else {
            out[o++] = *p++;
        }
    }
    out[o] = '\0';
    return 1;
}

static int json_get_bool(const char *json, const char *key, int fallback) {
    const char *p = json_find_key(json, key);
    if (!p) return fallback;
    if (strncmp(p, "true", 4) == 0) return 1;
    if (strncmp(p, "false", 5) == 0) return 0;
    return fallback;
}

static void py_send_raw(const char *line) {
    if (py_in_fd < 0) return;
    size_t len = strlen(line);
    ssize_t w = write(py_in_fd, line, len);
    (void)w;
}

static void py_ensure_started(void) {
    if (py_pid > 0 && py_in_fd >= 0 && py_out_fd >= 0) return;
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
        execl("/usr/bin/python3", "python3", "-u", "/opt/mac/mac-agent.py", (char *)NULL);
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
        py_rx[0] = '\0';
    } else {
        close(in_p[1]);
        close(out_p[0]);
    }
}

static void py_stop(void) {
    if (py_in_fd >= 0) {
        close(py_in_fd);
        py_in_fd = -1;
    }
    if (py_out_fd >= 0) {
        close(py_out_fd);
        py_out_fd = -1;
    }
    if (py_pid > 0) {
        kill(py_pid, SIGTERM);
        int reaped = 0;
        for (int i = 0; i < 8; i++) {
            pid_t r = waitpid(py_pid, NULL, WNOHANG);
            if (r == py_pid || (r < 0 && errno == ECHILD)) { reaped = 1; break; }
            usleep(12000);
        }
        if (!reaped) {
            kill(py_pid, SIGKILL);
            waitpid(py_pid, NULL, WNOHANG);
        }
        py_pid = -1;
    }
    py_rx_len = 0;
    py_rx[0] = '\0';
}

static void queue_mac_cmd(const char *action, const char *arg) {
    if (num_pending_cmds >= MAX_PENDING_CMDS) return;
    PendingMacCmd *c = &pending_cmds[num_pending_cmds++];
    snprintf(c->action, sizeof(c->action), "%s", action ? action : "");
    snprintf(c->arg, sizeof(c->arg), "%s", arg ? arg : "");
}

static void start_recording(uint64_t now_ms) {
    if (rec_pid > 0) return;
    if (!ag_has_key) {
        add_msg(MSG_ERR, "No DeepSeek API key in /opt/mac/deepseek.key", 0, 0);
        agent_draw();
        return;
    }
    stop_tts();
    init_xo1_mic();
    unlink(REC_WAV_PATH);
    pid_t p = fork();
    if (p == 0) {
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, 0); dup2(dn, 1); dup2(dn, 2); close(dn); }
        execlp("arecord", "arecord", "-q", "-D", "plughw:0,0",
               "-f", "S16_LE", "-r", "16000", "-c", "1", "-t", "wav", "-d", "30",
               REC_WAV_PATH, (char *)NULL);
        _exit(127);
    }
    if (p > 0) {
        rec_pid = p;
        rec_start_ms = now_ms;
        ag_state = ST_RECORDING;
        snprintf(ag_status_txt, sizeof(ag_status_txt), "Listening 0.0s - press [Tab] to send, [Esc] to cancel");
        agent_draw();
    }
}

static void stop_recording(int send_asr) {
    if (rec_pid <= 0) return;
    kill(rec_pid, SIGINT);
    for (int i = 0; i < 20; i++) {
        if (waitpid(rec_pid, NULL, WNOHANG) == rec_pid) { rec_pid = -1; break; }
        usleep(15000);
    }
    if (rec_pid > 0) {
        kill(rec_pid, SIGTERM);
        waitpid(rec_pid, NULL, 0);
        rec_pid = -1;
    }

    if (!send_asr) {
        ag_state = ST_IDLE;
        snprintf(ag_status_txt, sizeof(ag_status_txt), "Recording cancelled.");
        agent_draw();
        return;
    }

    py_ensure_started();
    ag_state = ST_ASR;
    snprintf(ag_status_txt, sizeof(ag_status_txt), "Transcribing speech via DeepSeek ASR...");
    char cmd[512];
    snprintf(cmd, sizeof(cmd),
             "{\"cmd\":\"asr\",\"wav\":\"%s\",\"web\":%s,\"tts\":%s,\"think\":%s,\"voice\":\"%s\"}\n",
             REC_WAV_PATH,
             opt_web ? "true" : "false",
             opt_tts ? "true" : "false",
             opt_think ? "true" : "false",
             VOICE_IDS[opt_voice_idx % 3]);
    py_send_raw(cmd);
    agent_draw();
}

static void send_user_text(const char *txt) {
    if (!txt || !txt[0]) return;
    stop_tts();
    py_ensure_started();
    add_msg(MSG_USER, txt, 0, 0);
    ag_state = opt_web ? ST_SEARCHING : ST_THINKING;
    snprintf(ag_status_txt, sizeof(ag_status_txt),
             opt_web ? "Macintosh is thinking (Web enabled)..." : "Macintosh is thinking...");
    char esc[1024], cmd[1400];
    json_escape(txt, esc, sizeof(esc));
    snprintf(cmd, sizeof(cmd),
             "{\"cmd\":\"chat\",\"text\":\"%s\",\"web\":%s,\"tts\":%s,\"think\":%s,\"voice\":\"%s\"}\n",
             esc,
             opt_web ? "true" : "false",
             opt_tts ? "true" : "false",
             opt_think ? "true" : "false",
             VOICE_IDS[opt_voice_idx % 3]);
    py_send_raw(cmd);
    agent_draw();
}

static void handle_py_line(const char *line) {
    char ev[32] = "";
    if (!json_get_str(line, "ev", ev, sizeof(ev))) return;

    if (strcmp(ev, "ready") == 0) {
        ag_has_key = json_get_bool(line, "has_key", 0);
        json_get_str(line, "model", ag_model, sizeof(ag_model));
        agent_draw();
    } else if (strcmp(ev, "state") == 0) {
        char st[32] = "", det[160] = "";
        json_get_str(line, "state", st, sizeof(st));
        json_get_str(line, "detail", det, sizeof(det));
        if (strcmp(st, "asr") == 0) ag_state = ST_ASR;
        else if (strcmp(st, "thinking") == 0) ag_state = ST_THINKING;
        else if (strcmp(st, "searching") == 0) ag_state = ST_SEARCHING;
        else if (strcmp(st, "tool") == 0) ag_state = ST_TOOL;
        else if (strcmp(st, "tts") == 0) ag_state = ST_TTS;
        else ag_state = ST_IDLE;
        snprintf(ag_status_txt, sizeof(ag_status_txt), "%s", det);
        agent_draw();
    } else if (strcmp(ev, "asr_text") == 0) {
        char txt[1024] = "";
        if (json_get_str(line, "text", txt, sizeof(txt)) && txt[0]) {
            add_msg(MSG_USER, txt, 1, 0);
            agent_draw();
        }
    } else if (strcmp(ev, "tool") == 0) {
        char lbl[256] = "";
        if (json_get_str(line, "label", lbl, sizeof(lbl)) && lbl[0]) {
            add_msg(MSG_TOOL, lbl, 0, 0);
            agent_draw();
        }
    } else if (strcmp(ev, "mac_exec") == 0) {
        char act[64] = "", arg[512] = "";
        json_get_str(line, "action", act, sizeof(act));
        json_get_str(line, "arg", arg, sizeof(arg));
        if (strcmp(act, "open_camera") == 0) {
            pending_close_camera = 1;
            queue_mac_cmd("open_camera_now", "");
        } else if (strcmp(act, "music_open") == 0 || strcmp(act, "music_play") == 0 ||
                   strcmp(act, "bili_open") == 0 || strcmp(act, "bili_play") == 0 || strcmp(act, "bili_podcast") == 0) {
            /* Auto-close Assistant once reply/TTS finishes and open 1984 NetEase / Bili 1984! */
            pending_close_camera = 1;
            queue_mac_cmd(act, arg);
        } else if (strcmp(act, "music_toggle") == 0 || strcmp(act, "music_next") == 0 ||
                   strcmp(act, "music_prev") == 0 || strcmp(act, "music_stop") == 0 ||
                   strcmp(act, "bili_pause") == 0 || strcmp(act, "bili_audio") == 0 ||
                   strcmp(act, "bili_danmaku") == 0 || strcmp(act, "bili_stop") == 0) {
            /* Background media controls run immediately without needing to close Assistant */
            if (ag_api.mac_cmd) ag_api.mac_cmd(act, arg);
        } else {
            /* Defer ALL Macintosh actions until window unmaps & Mini vMac resumes! */
            queue_mac_cmd(act, arg);
        }
        agent_draw();
    } else if (strcmp(ev, "reply") == 0) {
        static char rep[12288];
        if (json_get_str(line, "text", rep, sizeof(rep))) {
            int wu = json_get_bool(line, "web_used", 0);
            add_msg(MSG_MAC, rep, 0, wu);
            agent_draw();
        }
    } else if (strcmp(ev, "tts_wav") == 0) {
        char wp[256] = "";
        if (json_get_str(line, "path", wp, sizeof(wp)) && wp[0]) {
            play_tts_wav(wp);
            agent_draw();
        }
    } else if (strcmp(ev, "error") == 0) {
        char em[512] = "";
        if (json_get_str(line, "msg", em, sizeof(em))) {
            add_msg(MSG_ERR, em, 0, 0);
            agent_draw();
        }
    }
}

static void poll_py(void) {
    if (py_out_fd < 0) return;
    char tmp[1024];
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
        close(py_out_fd);
        py_out_fd = -1;
        if (py_pid > 0) { waitpid(py_pid, NULL, WNOHANG); py_pid = -1; }
    }
}

/* --- Keycode -> Printable ASCII --- */
static char ag_key_to_ascii(int code, int shift) {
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

static void scroll_by(int delta) {
    int vis_rows = (R_VIEW.h - 20) / 24;
    int max_top = (num_vlines > vis_rows) ? (num_vlines - vis_rows) : 0;
    scroll_top += delta;
    if (scroll_top < 0) scroll_top = 0;
    if (scroll_top > max_top) scroll_top = max_top;
    auto_scroll = (scroll_top >= max_top);
    agent_draw_view_only();
}

/* --- Public API --- */
void agent_init(Display *dpy, int scr_num, Window root_win, const MacAgentAPI *api) {
    ag_dpy = dpy;
    ag_scr = scr_num;
    ag_root = root_win;
    if (api) ag_api = *api;
}

void agent_shutdown(void) {
    if (rec_pid > 0) stop_recording(0);
    stop_tts();
    py_stop();
}

int agent_is_open(void) {
    return ag_open;
}

void agent_open(void) {
    if (ag_open || !ag_dpy) return;
    if (!ag_win) {
        XSetWindowAttributes a;
        a.override_redirect = True;
        a.background_pixel = WhitePixel(ag_dpy, ag_scr);
        a.border_pixel = BlackPixel(ag_dpy, ag_scr);
        a.event_mask = ButtonPressMask | ExposureMask;
        ag_win = XCreateWindow(ag_dpy, ag_root, AG_X, AG_Y, AG_W, AG_H, 0,
            CopyFromParent, InputOutput, CopyFromParent,
            CWOverrideRedirect | CWBackPixel | CWBorderPixel | CWEventMask, &a);
        Cursor cur = XCreateFontCursor(ag_dpy, XC_left_ptr);
        XDefineCursor(ag_dpy, ag_win, cur);
        ag_gc = XCreateGC(ag_dpy, ag_win, 0, NULL);
        if (xo_shm_init(&ag_surf, ag_dpy, ag_scr, AG_W, AG_H)) {
            ag_fb = ag_surf.px;
        }
    }

    ag_open = 1;
    shift_held = 0;
    ctrl_held = 0;
    num_pending_cmds = 0;
    pending_close_camera = 0;
    ag_last_anim_ms = ag_now_ms();
    ag_last_blink_ms = ag_last_anim_ms;
    if (ag_api.pause_mac) ag_api.pause_mac(1);

    ag_has_key = (access("/opt/mac/deepseek.key", R_OK) == 0 ||
                  (getenv("DEEPSEEK_API_KEY") && getenv("DEEPSEEK_API_KEY")[0] != '\0'));

    py_ensure_started();
    py_send_raw("{\"cmd\":\"status\"}\n");

    XMapRaised(ag_dpy, ag_win);
    /* Grab X11 keyboard so zero keystrokes leak into Mini vMac behind us */
    XGrabKeyboard(ag_dpy, ag_win, True, GrabModeAsync, GrabModeAsync, CurrentTime);
    agent_draw();
}

void agent_close(void) {
    if (!ag_open) return;
    if (rec_pid > 0) stop_recording(0);
    stop_tts();

    /* Cancel any in-flight DeepSeek request so stale replies/actions never leak on reopen */
    if (ag_state != ST_IDLE) {
        py_stop();
        ag_state = ST_IDLE;
        ag_status_txt[0] = '\0';
        num_pending_cmds = 0;
        pending_close_camera = 0;
    }

    if (ag_win && ag_dpy) {
        XUngrabKeyboard(ag_dpy, CurrentTime);
        XUnmapWindow(ag_dpy, ag_win);
        XSync(ag_dpy, False);
    }

    ag_open = 0;
    shift_held = 0;
    ctrl_held = 0;

    /* Copy pending actions before resuming Mac */
    PendingMacCmd cmds[MAX_PENDING_CMDS];
    int ncmds = num_pending_cmds;
    if (ncmds > 0) memcpy(cmds, pending_cmds, (size_t)ncmds * sizeof(PendingMacCmd));
    num_pending_cmds = 0;
    pending_close_camera = 0;

    if (ag_api.pause_mac) ag_api.pause_mac(0);

    /* Execute queued Macintosh actions AFTER Mini vMac is unfrozen & desktop repainted */
    if (ncmds > 0) {
        usleep(90000);
        for (int i = 0; i < ncmds; i++) {
            const char *act = cmds[i].action;
            const char *arg = cmds[i].arg;
            if (strcmp(act, "open_disk") == 0) {
                if (ag_api.open_disk) ag_api.open_disk(atoi(arg));
            } else if (strcmp(act, "mount_disk") == 0) {
                if (ag_api.mount_disk) ag_api.mount_disk(arg);
            } else if (strcmp(act, "mount_photo") == 0) {
                if (ag_api.mount_photo) ag_api.mount_photo(arg);
            } else if (ag_api.mac_cmd) {
                ag_api.mac_cmd(act, arg);
            }
            if (i + 1 < ncmds) usleep(50000);
        }
    }
}

void agent_toggle(void) {
    if (ag_open) agent_close();
    else agent_open();
}

void agent_send_text(const char *utf8_text) {
    if (!ag_open) agent_open();
    send_user_text(utf8_text);
}

void agent_toggle_record(void) {
    if (!ag_open) agent_open();
    if (ag_state == ST_RECORDING) stop_recording(1);
    else if (ag_state == ST_IDLE) start_recording(ag_now_ms());
}

void agent_on_child_exit(pid_t dead) {
    if (dead <= 0) return;
    if (dead == tts_pid) {
        tts_pid = -1;
        if (ag_open) agent_draw();
    } else if (dead == rec_pid) {
        rec_pid = -1;
        if (ag_open && ag_state == ST_RECORDING) {
            py_ensure_started();
            ag_state = ST_ASR;
            snprintf(ag_status_txt, sizeof(ag_status_txt), "Transcribing speech via DeepSeek ASR...");
            char cmd[512];
            snprintf(cmd, sizeof(cmd),
                     "{\"cmd\":\"asr\",\"wav\":\"%s\",\"web\":%s,\"tts\":%s,\"think\":%s,\"voice\":\"%s\"}\n",
                     REC_WAV_PATH,
                     opt_web ? "true" : "false",
                     opt_tts ? "true" : "false",
                     opt_think ? "true" : "false",
                     VOICE_IDS[opt_voice_idx % 3]);
            py_send_raw(cmd);
            agent_draw();
        }
    } else if (dead == py_pid) {
        py_pid = -1;
    }
}

void agent_tick(uint64_t now_ms) {
    if (!ag_open) return;
    poll_py();

    if (tts_pid > 0) {
        pid_t r = waitpid(tts_pid, NULL, WNOHANG);
        if (r == tts_pid || (r < 0 && errno == ECHILD)) {
            tts_pid = -1;
            agent_draw();
        }
    }

    if (pending_close_camera && ag_state == ST_IDLE && tts_pid <= 0) {
        agent_close();
        return;
    }

    if (rec_pid > 0) {
        pid_t r = waitpid(rec_pid, NULL, WNOHANG);
        if (r == rec_pid || (r < 0 && errno == ECHILD)) {
            agent_on_child_exit(rec_pid);
        }
    }

    if (ag_state == ST_RECORDING && now_ms > ag_last_anim_ms && now_ms - ag_last_anim_ms >= 200) {
        ag_last_anim_ms = now_ms;
        ag_anim_frame++;
        double sec = (now_ms > rec_start_ms) ? ((double)(now_ms - rec_start_ms) / 1000.0) : 0.0;
        snprintf(ag_status_txt, sizeof(ag_status_txt),
                 "Listening %.1fs - press [Tab] to send, [Esc] to cancel", sec);
        agent_draw_status_only();
    } else if ((ag_state != ST_IDLE || tts_pid > 0) && now_ms > ag_last_anim_ms && now_ms - ag_last_anim_ms >= 240) {
        ag_last_anim_ms = now_ms;
        ag_anim_frame++;
        agent_draw_status_only();
    }

    if (now_ms > ag_last_blink_ms && now_ms - ag_last_blink_ms >= 520) {
        ag_last_blink_ms = now_ms;
        ag_cursor_on = !ag_cursor_on;
        agent_draw_input_only();
    }
}

int agent_handle_xevent(const XEvent *ev) {
    if (!ag_open) return 0;
    if (ev->type == Expose && ev->xexpose.window == ag_win) {
        if (ev->xexpose.count == 0) {
            xo_shm_put(&ag_surf, ag_dpy, ag_win, ag_gc, ev->xexpose.x, ev->xexpose.y,
                       ev->xexpose.width, ev->xexpose.height);
            XFlush(ag_dpy);
        }
        return 1;
    }
    if (ev->type == ButtonPress && ev->xbutton.window == ag_win) {
        int x = ev->xbutton.x, y = ev->xbutton.y;
        if (ag_in(x, y, R_CLOSE)) {
            agent_close();
            return 1;
        }
        if (ag_in(x, y, R_CHK_WEB)) { opt_web = !opt_web; agent_draw(); return 1; }
        if (ag_in(x, y, R_CHK_TTS)) { opt_tts = !opt_tts; if (!opt_tts) stop_tts(); agent_draw(); return 1; }
        if (ag_in(x, y, R_CHK_THK)) { opt_think = !opt_think; agent_draw(); return 1; }
        if (ag_in(x, y, R_VOICE))   { opt_voice_idx = (opt_voice_idx + 1) % 3; agent_draw(); return 1; }
        if (ag_in(x, y, R_CLEAR)) {
            stop_tts();
            clear_messages();
            num_pending_cmds = 0;
            pending_close_camera = 0;
            py_send_raw("{\"cmd\":\"clear\"}\n");
            snprintf(ag_status_txt, sizeof(ag_status_txt), "Conversation cleared.");
            agent_draw();
            return 1;
        }
        if (ag_in(x, y, R_SB_UP)) { scroll_by(-3); return 1; }
        if (ag_in(x, y, R_SB_DN)) { scroll_by(+3); return 1; }
        if (ag_in(x, y, R_SB_SHAFT)) {
            int mid = R_SB_SHAFT.y + R_SB_SHAFT.h / 2;
            scroll_by(y < mid ? -8 : +8);
            return 1;
        }
        if (ag_in(x, y, R_BTN_MIC)) {
            if (ag_state == ST_RECORDING) stop_recording(1);
            else if (ag_state == ST_IDLE) start_recording(ag_now_ms());
            return 1;
        }
        if (ag_in(x, y, R_BTN_SEND)) {
            if (ag_state == ST_RECORDING) {
                stop_recording(1);
            } else if (inp_len > 0 && ag_state == ST_IDLE) {
                char copy[256];
                snprintf(copy, sizeof(copy), "%s", inp_buf);
                inp_buf[0] = '\0';
                inp_len = 0;
                send_user_text(copy);
            }
            return 1;
        }
        return 1;
    }
    return 0;
}

int agent_handle_key(int code, int val) {
    if (!ag_open) return 0;

    if (code == KEY_LEFTSHIFT || code == KEY_RIGHTSHIFT) {
        shift_held = (val != 0);
        return 1;
    }
    if (code == KEY_LEFTCTRL || code == KEY_RIGHTCTRL) {
        ctrl_held = (val != 0);
        return 1;
    }

    if (val == 0) return 1;

    /* OLPC XO-1 physical bezel: BTN_SOUTH=×(Cancel/Close), BTN_EAST=✓(Confirm/Send) */
    if (code == KEY_ESC || code == KEY_CAMERA || code == KEY_SEARCH || code == BTN_SOUTH) {
        if (val != 1) return 1;
        if (ag_state == ST_RECORDING) {
            stop_recording(0);
        } else if (tts_pid > 0) {
            stop_tts();
            agent_draw();
        } else {
            agent_close();
        }
        return 1;
    }

    if (ctrl_held && val == 1) {
        if (code == KEY_W) { opt_web = !opt_web; agent_draw(); return 1; }
        if (code == KEY_T) { opt_tts = !opt_tts; if (!opt_tts) stop_tts(); agent_draw(); return 1; }
        if (code == KEY_V) { opt_voice_idx = (opt_voice_idx + 1) % 3; agent_draw(); return 1; }
        if (code == KEY_L) {
            stop_tts();
            clear_messages();
            num_pending_cmds = 0;
            py_send_raw("{\"cmd\":\"clear\"}\n");
            snprintf(ag_status_txt, sizeof(ag_status_txt), "Conversation cleared.");
            agent_draw();
            return 1;
        }
        return 1;
    }

    /* Tab or Bezel Top Circle toggles Voice Recording (DeepSeek ASR) */
    if ((code == KEY_TAB || code == BTN_NORTH) && val == 1) {
        if (ag_state == ST_RECORDING) stop_recording(1);
        else if (ag_state == ST_IDLE) start_recording(ag_now_ms());
        return 1;
    }

    /* Scroll history */
    if (code == KEY_UP || code == BTN_DPAD_UP)       { scroll_by(-2); return 1; }
    if (code == KEY_DOWN || code == BTN_DPAD_DOWN)   { scroll_by(+2); return 1; }
    if (code == KEY_PAGEUP)                          { scroll_by(-10); return 1; }
    if (code == KEY_PAGEDOWN)                        { scroll_by(+10); return 1; }

    /* Return or Bezel Checkmark (BTN_EAST=✓) sends text or finishes recording */
    if ((code == KEY_ENTER || code == BTN_EAST) && val == 1) {
        if (ag_state == ST_RECORDING) {
            stop_recording(1);
        } else if (inp_len > 0 && ag_state == ST_IDLE) {
            char copy[256];
            snprintf(copy, sizeof(copy), "%s", inp_buf);
            inp_buf[0] = '\0';
            inp_len = 0;
            send_user_text(copy);
        }
        return 1;
    }

    /* Space when input empty stops TTS playback */
    if (code == KEY_SPACE && val == 1 && inp_len == 0 && tts_pid > 0) {
        stop_tts();
        agent_draw();
        return 1;
    }

    if (code == KEY_BACKSPACE) {
        if (inp_len > 0) {
            inp_buf[--inp_len] = '\0';
            agent_draw_input_only();
        }
        return 1;
    }

    char ch = ag_key_to_ascii(code, shift_held);
    if (ch && inp_len < (int)sizeof(inp_buf) - 2) {
        inp_buf[inp_len++] = ch;
        inp_buf[inp_len] = '\0';
        agent_draw_input_only();
    }
    return 1;
}
