/*
 * xo1_shell.c - Modern 16-bit True-Color Chinese Linux Host Shell for OLPC XO-1
 *
 * Intentional visual dissociation ("解离感"):
 *   - Shrinks the 1984 1-bit monochrome Macintosh screen to crisp 1:1 (600x450)
 *     floating at center stage inside a contemporary dark obsidian Linux Host UI.
 *   - Anti-aliased Inter + DejaVu Sans Mono + WQY MicroHei (UTF-8 CJK) via FreeType 2.
 *   - Host-oriented controls:
 *       1: 截屏管理 (live PNG preview, capture, delete, 1-tap phone LAN HTTP share)
 *       2: Wi-Fi 网络 (scan, signal bars, password connect, DHCP)
 *       3: 退出到终端 (stop Mac cleanly -> Linux tty1)
 *       4: 恢复游戏盘 (restore clean games.dsk -> disk3.dsk)
 *       5: 重启 Mac / 6: 重启电脑 / 7: 安全关机
 */

#define _GNU_SOURCE
#include "xo1_shell.h"
#include "xo1_font.h"
#include "xo1_shm.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <net/if.h>
#include <arpa/inet.h>
#include <linux/input.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/cursorfont.h>
#include <png.h>

#include <ft2build.h>
#include FT_FREETYPE_H

#define SH_W 1200
#define SH_H 900
#define SHOTS_DIR "/opt/mac/screenshots"
#define ROMS_DIR  "/opt/mac/roms"
#define SAVES_DIR "/opt/mac/roms/saves"

/* --- RGB565 Color Palette (Modern Dark Obsidian / Slate) --- */
static inline uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b) {
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static inline uint16_t blend565(uint16_t bg, uint16_t fg, uint8_t a) {
    if (a == 0) return bg;
    if (a == 255) return fg;
    uint32_t br = (bg >> 11) & 0x1F, bgc = (bg >> 5) & 0x3F, bb = bg & 0x1F;
    uint32_t fr = (fg >> 11) & 0x1F, fgc = (fg >> 5) & 0x3F, fb = fg & 0x1F;
    uint32_t ia = 255 - a;
    uint32_t r = (br * ia + fr * a + 127) / 255;
    uint32_t g = (bgc * ia + fgc * a + 127) / 255;
    uint32_t b = (bb * ia + fb * a + 127) / 255;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

#define COL_BG          rgb565(11, 15, 23)     /* #0B0F17 Obsidian canvas */
#define COL_TOPBAR      rgb565(16, 22, 35)     /* #101623 Header bar */
#define COL_CARD        rgb565(20, 27, 41)     /* #141B29 Surface card */
#define COL_CARD_HI     rgb565(28, 39, 60)     /* #1C273C Highlighted card */
#define COL_INSET       rgb565(13, 18, 29)     /* #0D121D Input/inset well */
#define COL_BORDER      rgb565(56, 72, 102)    /* #384866 Crisp border for XO-1 LCD */
#define COL_BORDER_HI   rgb565(56, 189, 248)   /* #38BDF8 Sky accent border */
#define COL_TEXT        rgb565(248, 250, 252)  /* #F8FAFC Bright primary text */
#define COL_TEXT_SEC    rgb565(203, 213, 225)  /* #CBD5E1 High-contrast secondary text */
#define COL_TEXT_MUTED  rgb565(148, 163, 184)  /* #94A3B8 Clear readable muted label */
#define COL_SKY         rgb565(56, 189, 248)   /* #38BDF8 Sky Blue */
#define COL_SKY_DIM     rgb565(18, 48, 72)     /* #123048 Sky tint */
#define COL_EMERALD     rgb565(34, 197, 94)    /* #22C55E Connected / OK */
#define COL_EMERALD_DIM rgb565(17, 50, 36)     /* #113224 Emerald tint */
#define COL_AMBER       rgb565(245, 158, 11)   /* #F59E0B Amber / E-Paper */
#define COL_AMBER_DIM   rgb565(56, 39, 14)     /* #38270E Amber tint */
#define COL_ROSE        rgb565(244, 63, 94)    /* #F43F5E Danger / Power */
#define COL_ROSE_DIM    rgb565(58, 20, 32)     /* #3A1420 Rose tint */
#define COL_INDIGO      rgb565(129, 140, 248)  /* #818CF8 Storage / Disk */
#define COL_INDIGO_DIM  rgb565(32, 36, 68)     /* #202444 Indigo tint */
#define COL_TRACK       rgb565(30, 41, 59)     /* #1E293B Progress track */

/* --- Framebuffer & X11 State --- */
static Display *sh_dpy = NULL;
static int sh_scr = 0;
static Window sh_root = 0;
static Window sh_win = 0;
static GC sh_gc = 0;
static XoShmBuf sh_surf;
static ShellHostAPI host_api;

static uint16_t *sh_fb = NULL;
static uint16_t mac_thumb[600 * 450];
static uint16_t mac_stage_fb[840 * 630];
static int mac_thumb_valid = 0;
static int mac_stage_valid = 0;

/* Active render target (defaults to sh_fb 1200x900; temporarily switched for toast HUD) */
static uint16_t *cur_fb = NULL;
static int cur_fb_w = SH_W;
static int cur_fb_h = SH_H;

static int is_open = 0;
static uint64_t last_telem_ms = 0;
static int telem_wifi_pending = 0;

/* --- FreeType UTF-8 Font Engine (Inter/Mono + WQY MicroHei CJK Fallback) --- */
enum {
    F_REG_13 = 0,
    F_REG_15,
    F_BOLD_13,
    F_BOLD_15,
    F_BOLD_18,
    F_BOLD_22,
    F_MONO_13,
    F_MONO_15,
    F_COUNT
};

#define GLYPH_CACHE_SZ 2048

typedef struct {
    uint32_t key; /* (slot << 24) | (cp & 0xFFFFFF) */
    uint8_t used;
    int16_t w, h, left, top, adv;
    uint8_t *bits;
} CachedGlyph;

static FT_Library ft_lib = NULL;
static FT_Face ft_faces[F_COUNT];
static FT_Face ft_cjk_faces[F_COUNT];
static CachedGlyph glyph_ht[GLYPH_CACHE_SZ];
static int glyph_count = 0;
static int ft_ready = 0;

static void init_fonts(void) {
    if (ft_ready) return;
    if (FT_Init_FreeType(&ft_lib) != 0) return;

    const char *reg_candidates[] = {
        "/usr/share/fonts/opentype/inter/Inter-Regular.otf",
        "/usr/share/fonts/truetype/inter/Inter-Regular.ttf",
        "/usr/share/fonts/opentype/inter/InterDisplay-Regular.otf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        NULL
    };
    const char *bold_candidates[] = {
        "/usr/share/fonts/opentype/inter/Inter-SemiBold.otf",
        "/usr/share/fonts/opentype/inter/Inter-Bold.otf",
        "/usr/share/fonts/truetype/inter/Inter-SemiBold.ttf",
        "/usr/share/fonts/truetype/inter/Inter-Bold.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
        NULL
    };
    const char *mono_candidates[] = {
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        NULL
    };
    const char *cjk_candidates[] = {
        "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc",
        "/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc",
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
        NULL
    };

    const char *reg_path = NULL, *bold_path = NULL, *mono_path = NULL, *cjk_path = NULL;
    for (int i = 0; reg_candidates[i]; i++)
        if (access(reg_candidates[i], R_OK) == 0) { reg_path = reg_candidates[i]; break; }
    for (int i = 0; bold_candidates[i]; i++)
        if (access(bold_candidates[i], R_OK) == 0) { bold_path = bold_candidates[i]; break; }
    for (int i = 0; mono_candidates[i]; i++)
        if (access(mono_candidates[i], R_OK) == 0) { mono_path = mono_candidates[i]; break; }
    for (int i = 0; cjk_candidates[i]; i++)
        if (access(cjk_candidates[i], R_OK) == 0) { cjk_path = cjk_candidates[i]; break; }
    if (!bold_path) bold_path = reg_path;
    if (!mono_path) mono_path = reg_path;

    struct { const char *path; int px; int cjk_px; } spec[F_COUNT] = {
        { reg_path,  13, 14 },
        { reg_path,  15, 16 },
        { bold_path, 13, 14 },
        { bold_path, 15, 16 },
        { bold_path, 18, 19 },
        { bold_path, 22, 23 },
        { mono_path, 13, 14 },
        { mono_path, 15, 16 },
    };

    for (int i = 0; i < F_COUNT; i++) {
        ft_faces[i] = NULL;
        ft_cjk_faces[i] = NULL;
        if (spec[i].path && FT_New_Face(ft_lib, spec[i].path, 0, &ft_faces[i]) == 0) {
            FT_Set_Pixel_Sizes(ft_faces[i], 0, (FT_UInt)spec[i].px);
        }
        if (cjk_path && FT_New_Face(ft_lib, cjk_path, 0, &ft_cjk_faces[i]) == 0) {
            FT_Set_Pixel_Sizes(ft_cjk_faces[i], 0, (FT_UInt)spec[i].cjk_px);
        }
    }
    memset(glyph_ht, 0, sizeof(glyph_ht));
    glyph_count = 0;
    ft_ready = 1;
}

static void clear_glyph_cache(void) {
    for (int i = 0; i < GLYPH_CACHE_SZ; i++) {
        if (glyph_ht[i].bits) {
            free(glyph_ht[i].bits);
            glyph_ht[i].bits = NULL;
        }
        glyph_ht[i].used = 0;
    }
    glyph_count = 0;
}

static CachedGlyph *get_glyph_cp(int slot, uint32_t cp) {
    if (slot < 0 || slot >= F_COUNT) slot = 0;
    if (glyph_count > (GLYPH_CACHE_SZ * 3) / 4) clear_glyph_cache();

    uint32_t key = ((uint32_t)slot << 24) | (cp & 0x00FFFFFFu);
    uint32_t h = (key * 2654435761u) & (GLYPH_CACHE_SZ - 1);
    for (int probe = 0; probe < GLYPH_CACHE_SZ; probe++) {
        uint32_t idx = (h + (uint32_t)probe) & (GLYPH_CACHE_SZ - 1);
        CachedGlyph *g = &glyph_ht[idx];
        if (g->used) {
            if (g->key == key) return g;
            continue;
        }
        g->used = 1;
        g->key = key;
        g->w = g->h = g->left = g->top = g->adv = 0;
        g->bits = NULL;
        glyph_count++;

        /* Choose primary Latin face if it has the glyph (and cp < 0x2000), else CJK face */
        FT_Face face = NULL;
        if (cp < 0x2E00 && ft_faces[slot] && FT_Get_Char_Index(ft_faces[slot], (FT_ULong)cp) != 0) {
            face = ft_faces[slot];
        } else if (ft_cjk_faces[slot] && FT_Get_Char_Index(ft_cjk_faces[slot], (FT_ULong)cp) != 0) {
            face = ft_cjk_faces[slot];
        } else if (ft_faces[slot] && FT_Get_Char_Index(ft_faces[slot], (FT_ULong)cp) != 0) {
            face = ft_faces[slot];
        } else {
            face = ft_faces[slot] ? ft_faces[slot] : ft_cjk_faces[slot];
        }
        if (!face) return g;
        if (FT_Load_Char(face, (FT_ULong)cp, FT_LOAD_RENDER) != 0) return g;

        FT_GlyphSlot gs = face->glyph;
        g->w = (int16_t)gs->bitmap.width;
        g->h = (int16_t)gs->bitmap.rows;
        g->left = (int16_t)gs->bitmap_left;
        g->top = (int16_t)gs->bitmap_top;
        g->adv = (int16_t)(gs->advance.x >> 6);
        if (g->w > 0 && g->h > 0) {
            g->bits = (uint8_t *)malloc((size_t)(g->w * g->h));
            if (g->bits) {
                for (int y = 0; y < g->h; y++) {
                    memcpy(g->bits + y * g->w, gs->bitmap.buffer + y * gs->bitmap.pitch, (size_t)g->w);
                }
            }
        }
        return g;
    }
    return &glyph_ht[0];
}

static uint32_t next_utf8(const char **sp) {
    const unsigned char *s = (const unsigned char *)(*sp);
    if (*s < 0x80) { *sp += 1; return *s; }
    if ((s[0] & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) {
        uint32_t cp = ((uint32_t)(s[0] & 0x1F) << 6) | (uint32_t)(s[1] & 0x3F);
        *sp += 2;
        return cp;
    }
    if ((s[0] & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        uint32_t cp = ((uint32_t)(s[0] & 0x0F) << 12) | ((uint32_t)(s[1] & 0x3F) << 6) | (uint32_t)(s[2] & 0x3F);
        *sp += 3;
        return cp;
    }
    if ((s[0] & 0xF8) == 0xF0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) {
        uint32_t cp = ((uint32_t)(s[0] & 0x07) << 18) | ((uint32_t)(s[1] & 0x3F) << 12) |
                      ((uint32_t)(s[2] & 0x3F) << 6) | (uint32_t)(s[3] & 0x3F);
        *sp += 4;
        return cp;
    }
    *sp += 1;
    return '?';
}

/* --- Drawing Primitives --- */
static inline void px_set(int x, int y, uint16_t c) {
    if ((unsigned)x < (unsigned)cur_fb_w && (unsigned)y < (unsigned)cur_fb_h)
        cur_fb[y * cur_fb_w + x] = c;
}

static inline void px_blend(int x, int y, uint16_t c, uint8_t a) {
    if ((unsigned)x < (unsigned)cur_fb_w && (unsigned)y < (unsigned)cur_fb_h) {
        uint16_t *p = &cur_fb[y * cur_fb_w + x];
        *p = blend565(*p, c, a);
    }
}

static void sh_fill_rect(int x, int y, int w, int h, uint16_t c) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > cur_fb_w) w = cur_fb_w - x;
    if (y + h > cur_fb_h) h = cur_fb_h - y;
    if (w <= 0 || h <= 0) return;
    for (int j = y; j < y + h; j++) {
        uint16_t *row = cur_fb + j * cur_fb_w + x;
        for (int i = 0; i < w; i++) row[i] = c;
    }
}

static void sh_rrect(int x, int y, int w, int h, int r, uint16_t fill, int has_border, uint16_t border, int bw) {
    if (w <= 0 || h <= 0) return;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    if (r < 0) r = 0;

    int y0 = y < 0 ? 0 : y;
    int y1 = (y + h > cur_fb_h) ? cur_fb_h : (y + h);
    int x0 = x < 0 ? 0 : x;
    int x1 = (x + w > cur_fb_w) ? cur_fb_w : (x + w);

    /* Pure-integer rounded rectangle (zero per-pixel sqrtf on 433MHz Geode LX!) */
    int r2 = r * 2;
    int outer2 = r2 * r2;
    int inner_r = r - bw;
    if (inner_r < 0) inner_r = 0;
    int inner2 = (inner_r * 2) * (inner_r * 2);

    for (int py = y0; py < y1; py++) {
        int ly = py - y;
        uint16_t *row = cur_fb + py * cur_fb_w;
        if (ly >= r && ly < h - r) {
            if (!has_border || bw <= 0) {
                for (int px = x0; px < x1; px++) row[px] = fill;
            } else {
                int lx_l = x + bw, lx_r = x + w - bw;
                if (lx_l > x1) lx_l = x1;
                if (lx_r < x0) lx_r = x0;
                for (int px = x0; px < lx_l; px++) row[px] = border;
                for (int px = (lx_l > x0 ? lx_l : x0); px < (lx_r < x1 ? lx_r : x1); px++) row[px] = fill;
                for (int px = (lx_r > x0 ? lx_r : x0); px < x1; px++) row[px] = border;
            }
            continue;
        }
        int dy2 = (ly < r) ? (2 * ly - (r2 - 1)) : (2 * (ly - (h - r)) + 1);
        int dy2_sq = dy2 * dy2;
        int is_tb_border = has_border && (ly < bw || ly >= h - bw);
        for (int px = x0; px < x1; px++) {
            int lx = px - x;
            if (lx >= r && lx < w - r) {
                row[px] = is_tb_border ? border : fill;
                continue;
            }
            int dx2 = (lx < r) ? (2 * lx - (r2 - 1)) : (2 * (lx - (w - r)) + 1);
            int d2 = dx2 * dx2 + dy2_sq;
            if (d2 > outer2) continue;
            row[px] = (has_border && d2 >= inner2) ? border : fill;
        }
    }
}

static void sh_circle(int cx, int cy, int r, uint16_t col) {
    for (int dy = -r - 1; dy <= r + 1; dy++) {
        for (int dx = -r - 1; dx <= r + 1; dx++) {
            float d = sqrtf((float)(dx * dx + dy * dy));
            if (d <= (float)r - 0.5f) px_set(cx + dx, cy + dy, col);
            else if (d < (float)r + 0.5f) {
                uint8_t a = (uint8_t)(((float)r + 0.5f - d) * 255.0f);
                px_blend(cx + dx, cy + dy, col, a);
            }
        }
    }
}

static void sh_ring_arc(int cx, int cy, float r, float thick, float deg0, float deg1, uint16_t col) {
    int rad = (int)ceilf(r + thick) + 1;
    for (int dy = -rad; dy <= rad; dy++) {
        for (int dx = -rad; dx <= rad; dx++) {
            float d = sqrtf((float)(dx * dx + dy * dy));
            float diff = fabsf(d - r);
            if (diff > thick * 0.5f + 0.8f) continue;
            float ang = atan2f((float)dy, (float)dx) * 180.0f / 3.14159265f;
            if (ang < -180.0f) ang += 360.0f;
            int in = 0;
            if (deg0 <= deg1) in = (ang >= deg0 && ang <= deg1);
            else in = (ang >= deg0 || ang <= deg1);
            if (!in) continue;
            float cov = (thick * 0.5f + 0.6f) - diff;
            if (cov > 1.0f) cov = 1.0f;
            if (cov > 0.0f) px_blend(cx + dx, cy + dy, col, (uint8_t)(cov * 255.0f));
        }
    }
}

static int sh_text_w(int slot, const char *s) {
    if (!s) return 0;
    if (!ft_faces[slot] && !ft_cjk_faces[slot]) return (int)strlen(s) * 9;
    int w = 0;
    while (*s) {
        uint32_t cp = next_utf8(&s);
        CachedGlyph *g = get_glyph_cp(slot, cp);
        w += g->adv;
    }
    return w;
}

static void sh_text(int slot, int x, int baseline_y, const char *s, uint16_t col) {
    if (!s) return;
    if (!ft_faces[slot] && !ft_cjk_faces[slot]) {
        int cx = x;
        for (; *s; s++, cx += 9) {
            unsigned char uc = (unsigned char)*s;
            if (uc < 32 || uc > 126) continue;
            const uint8_t *bm = xo1_font8x8[uc - 32];
            for (int r = 0; r < 8; r++)
                for (int c = 0; c < 8; c++)
                    if (bm[r] & (0x80 >> c)) px_set(cx + c, baseline_y - 8 + r, col);
        }
        return;
    }
    int cx = x;
    while (*s) {
        uint32_t cp = next_utf8(&s);
        CachedGlyph *g = get_glyph_cp(slot, cp);
        if (g->bits) {
            int gx = cx + g->left;
            int gy = baseline_y - g->top;
            for (int r = 0; r < g->h; r++) {
                int py = gy + r;
                if ((unsigned)py >= (unsigned)cur_fb_h) continue;
                uint16_t *dst = cur_fb + py * cur_fb_w;
                const uint8_t *src = g->bits + r * g->w;
                for (int c = 0; c < g->w; c++) {
                    int px = gx + c;
                    uint8_t a = src[c];
                    if (a && (unsigned)px < (unsigned)cur_fb_w) dst[px] = blend565(dst[px], col, a);
                }
            }
        }
        cx += g->adv;
    }
}

/* UTF-8 safe clipping with ellipsis */
static void sh_text_clip(int slot, int x, int baseline_y, int max_w, const char *s, uint16_t col) {
    if (!s) return;
    if (sh_text_w(slot, s) <= max_w) {
        sh_text(slot, x, baseline_y, s, col);
        return;
    }
    int ell_w = sh_text_w(slot, "...");
    int limit = max_w - ell_w;
    if (limit <= 0) return;

    char buf[256];
    int out_len = 0;
    int cur_w = 0;
    const char *p = s;
    while (*p) {
        const char *prev = p;
        uint32_t cp = next_utf8(&p);
        int adv = get_glyph_cp(slot, cp)->adv;
        int clen = (int)(p - prev);
        if (cur_w + adv > limit || out_len + clen + 4 >= (int)sizeof(buf)) break;
        memcpy(buf + out_len, prev, (size_t)clen);
        out_len += clen;
        cur_w += adv;
    }
    memcpy(buf + out_len, "...", 4);
    sh_text(slot, x, baseline_y, buf, col);
}

static void sh_text_center(int slot, int rx, int rw, int baseline_y, const char *s, uint16_t col) {
    int tw = sh_text_w(slot, s);
    sh_text(slot, rx + (rw - tw) / 2, baseline_y, s, col);
}

static void sh_progress(int x, int y, int w, int h, int pct, uint16_t track, uint16_t fill) {
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    sh_rrect(x, y, w, h, h / 2, track, 0, 0, 0);
    int fw = (w * pct) / 100;
    if (fw > 0) {
        if (fw < h) fw = h;
        if (fw > w) fw = w;
        sh_rrect(x, y, fw, h, h / 2, fill, 0, 0, 0);
    }
}

/* Crisp 1-bit thresholded text for authentic 1984 Macintosh OSD boxes */
static void sh_text_1bit(int slot, int x, int baseline_y, int max_w, const char *s, uint16_t col) {
    if (!s) return;
    int cx = x;
    int limit = x + max_w;
    while (*s) {
        uint32_t cp = next_utf8(&s);
        CachedGlyph *g = get_glyph_cp(slot, cp);
        if (cx + g->adv > limit) break;
        if (g->bits) {
            int gx = cx + g->left;
            int gy = baseline_y - g->top;
            for (int r = 0; r < g->h; r++) {
                int py = gy + r;
                if ((unsigned)py >= (unsigned)cur_fb_h) continue;
                uint16_t *dst = cur_fb + py * cur_fb_w;
                const uint8_t *src = g->bits + r * g->w;
                for (int c = 0; c < g->w; c++) {
                    int px = gx + c;
                    if (src[c] >= 108 && (unsigned)px < (unsigned)cur_fb_w) dst[px] = col;
                }
            }
        }
        cx += g->adv;
    }
}

static void draw_mac_alert_frame(int w, int h) {
    const uint16_t WHT = 0xFFFF;
    const uint16_t BLK = 0x0000;
    /* Classic 1984 Macintosh 50% stipple background around hard drop shadow */
    for (int y = 0; y < h; y++) {
        uint16_t *row = cur_fb + y * cur_fb_w;
        for (int x = 0; x < w; x++) row[x] = ((x + y) & 1) ? WHT : BLK;
    }
    /* Hard black offset drop shadow (+3, +3) */
    sh_fill_rect(3, 3, w - 3, h - 3, BLK);
    /* Crisp pure white dialog surface */
    int bw = w - 3, bh = h - 3;
    sh_fill_rect(0, 0, bw, bh, WHT);
    /* Classic Mac dBoxProc double border: 2px outer black + 2px white + 1px inner black */
    sh_fill_rect(0, 0, bw, 2, BLK);
    sh_fill_rect(0, bh - 2, bw, 2, BLK);
    sh_fill_rect(0, 0, 2, bh, BLK);
    sh_fill_rect(bw - 2, 0, 2, bh, BLK);

    sh_fill_rect(4, 4, bw - 8, 1, BLK);
    sh_fill_rect(4, bh - 5, bw - 8, 1, BLK);
    sh_fill_rect(4, 4, 1, bh - 8, BLK);
    sh_fill_rect(bw - 5, 4, 1, bh - 8, BLK);
}

static void draw_mac_icon_sun(int cx, int cy) {
    const uint16_t BLK = 0x0000;
    /* 1984 1-bit Sun icon */
    sh_fill_rect(cx - 4, cy - 4, 9, 9, BLK);
    sh_fill_rect(cx - 2, cy - 2, 5, 5, 0xFFFF);
    sh_fill_rect(cx - 1, cy - 1, 3, 3, BLK);
    /* 8 pixel rays */
    sh_fill_rect(cx, cy - 9, 1, 3, BLK);
    sh_fill_rect(cx, cy + 7, 1, 3, BLK);
    sh_fill_rect(cx - 9, cy, 3, 1, BLK);
    sh_fill_rect(cx + 7, cy, 3, 1, BLK);
    sh_fill_rect(cx - 7, cy - 7, 2, 2, BLK);
    sh_fill_rect(cx + 6, cy - 7, 2, 2, BLK);
    sh_fill_rect(cx - 7, cy + 6, 2, 2, BLK);
    sh_fill_rect(cx + 6, cy + 6, 2, 2, BLK);
}

static void draw_mac_icon_speaker(int cx, int cy, int muted) {
    const uint16_t BLK = 0x0000;
    /* Classic 1984 Mac Control Panel speaker silhouette */
    sh_fill_rect(cx - 8, cy - 3, 4, 7, BLK);
    for (int i = 0; i < 5; i++) {
        sh_fill_rect(cx - 4 + i, cy - 3 - i, 1, 7 + i * 2, BLK);
    }
    if (muted) {
        for (int i = -4; i <= 4; i++) {
            px_set(cx + 6 + i, cy + i, BLK);
            px_set(cx + 7 + i, cy + i, BLK);
            px_set(cx + 6 + i, cy - i, BLK);
            px_set(cx + 7 + i, cy - i, BLK);
        }
    } else {
        sh_fill_rect(cx + 3, cy - 3, 2, 7, BLK);
        sh_fill_rect(cx + 6, cy - 5, 2, 11, BLK);
        sh_fill_rect(cx + 9, cy - 7, 2, 15, BLK);
    }
}

/* Classic 1984 Macintosh 1-bit Toast OSD Renderer */
void shell_render_toast(uint16_t *fb_out, int w, int h, const char *utf8_msg) {
    init_fonts();
    uint16_t *save_fb = cur_fb;
    int save_w = cur_fb_w, save_h = cur_fb_h;
    cur_fb = fb_out;
    cur_fb_w = w;
    cur_fb_h = h;

    draw_mac_alert_frame(w, h);
    /* Classic tiny black diamond bullet + crisp 1-bit text centered */
    const char *msg = utf8_msg ? utf8_msg : "";
    int tw = sh_text_w(F_BOLD_15, msg);
    int tx = (w - 3 - tw) / 2;
    if (tx < 18) tx = 18;
    sh_text_1bit(F_BOLD_15, tx, (h - 3) / 2 + 6, w - 36, msg, 0x0000);

    cur_fb = save_fb;
    cur_fb_w = save_w;
    cur_fb_h = save_h;
}

/* Classic 1984 Macintosh Control Panel Meter OSD (kind: 1=Brightness, 2=Volume) */
void shell_render_toast_meter(uint16_t *fb_out, int w, int h, int kind,
                              const char *title, int level, int max_level, const char *val_str) {
    init_fonts();
    uint16_t *save_fb = cur_fb;
    int save_w = cur_fb_w, save_h = cur_fb_h;
    cur_fb = fb_out;
    cur_fb_w = w;
    cur_fb_h = h;

    draw_mac_alert_frame(w, h);

    int cy = (h - 3) / 2;
    if (kind == 1) draw_mac_icon_sun(26, cy);
    else draw_mac_icon_speaker(26, cy, level <= 0);

    sh_text_1bit(F_BOLD_15, 46, cy + 6, 110, title ? title : "", 0x0000);

    /* Classic 1984 Mac segmented progress meter */
    int segs = (kind == 1 && max_level == 15) ? 15 : 16;
    int bx = 148;
    int bw = 276;
    int bh = 18;
    int by = cy - bh / 2;
    /* Outer 2px black trough */
    sh_fill_rect(bx, by, bw, bh, 0x0000);
    sh_fill_rect(bx + 2, by + 2, bw - 4, bh - 4, 0xFFFF);

    int filled = (max_level > 0) ? ((level * segs + max_level / 2) / max_level) : 0;
    if (filled < 0) filled = 0;
    if (filled > segs) filled = segs;

    int inner_x = bx + 4;
    int inner_w = bw - 8;
    for (int i = 0; i < segs; i++) {
        int sx0 = inner_x + (i * inner_w) / segs;
        int sx1 = inner_x + ((i + 1) * inner_w) / segs - 2;
        if (sx1 <= sx0) sx1 = sx0 + 1;
        if (i < filled) {
            sh_fill_rect(sx0, by + 4, sx1 - sx0, bh - 8, 0x0000);
        } else {
            /* Subtle 1-bit center dot for unfilled ticks */
            px_set((sx0 + sx1) / 2, cy, 0x0000);
        }
    }

    const char *vs = val_str ? val_str : "";
    int vw = sh_text_w(F_MONO_15, vs);
    int vx = (w - 18) - vw;
    if (vx < bx + bw + 8) vx = bx + bw + 8;
    sh_text_1bit(F_MONO_15, vx, cy + 6, w - vx - 12, vs, 0x0000);

    cur_fb = save_fb;
    cur_fb_w = save_w;
    cur_fb_h = save_h;
}

int shell_text_width_slot(int slot, const char *utf8) {
    init_fonts();
    return sh_text_w(slot, utf8);
}

int shell_next_utf8_adv(int slot, const char **sp) {
    init_fonts();
    if (!sp || !*sp || !**sp) return 0;
    uint32_t cp = next_utf8(sp);
    if (!ft_faces[slot] && !ft_cjk_faces[slot]) return 9;
    return get_glyph_cp(slot, cp)->adv;
}

void shell_draw_text_1bit_slot(uint16_t *fb_out, int fb_w, int fb_h, int slot,
                               int x, int baseline_y, int max_w, const char *utf8, uint16_t col) {
    init_fonts();
    uint16_t *save_fb = cur_fb;
    int save_w = cur_fb_w, save_h = cur_fb_h;
    cur_fb = fb_out;
    cur_fb_w = fb_w;
    cur_fb_h = fb_h;
    sh_text_1bit(slot, x, baseline_y, max_w, utf8, col);
    cur_fb = save_fb;
    cur_fb_w = save_w;
    cur_fb_h = save_h;
}

/* --- Crisp Vector Icons --- */
static void icon_wifi(int cx, int cy, int level, uint16_t col) {
    uint16_t dim = rgb565(56, 70, 96);
    sh_circle(cx, cy + 7, 2, level >= 1 ? col : dim);
    sh_ring_arc(cx, cy + 7, 6.5f, 2.0f, -135.0f, -45.0f, level >= 1 ? col : dim);
    sh_ring_arc(cx, cy + 7, 11.0f, 2.0f, -135.0f, -45.0f, level >= 2 ? col : dim);
    sh_ring_arc(cx, cy + 7, 15.5f, 2.0f, -135.0f, -45.0f, level >= 3 ? col : dim);
}

static void icon_battery(int x, int y, int pct, int charging) {
    uint16_t col = charging ? COL_EMERALD : (pct <= 15 ? COL_ROSE : (pct <= 30 ? COL_AMBER : COL_TEXT));
    sh_rrect(x, y, 28, 15, 3, COL_INSET, 1, COL_TEXT_SEC, 1);
    sh_fill_rect(x + 28, y + 4, 3, 7, COL_TEXT_SEC);
    int fw = (22 * (pct < 0 ? 0 : (pct > 100 ? 100 : pct))) / 100;
    if (fw > 0) sh_fill_rect(x + 3, y + 3, fw, 9, col);
}

static void icon_gamepad(int cx, int cy, uint16_t col) {
    sh_rrect(cx - 13, cy - 9, 26, 18, 6, COL_INSET, 1, col, 2);
    /* Mini D-pad left */
    sh_fill_rect(cx - 9, cy - 1, 7, 2, col);
    sh_fill_rect(cx - 6, cy - 4, 2, 7, col);
    /* Mini A/B dots right */
    sh_circle(cx + 7, cy - 2, 2, col);
    sh_circle(cx + 3, cy + 2, 2, col);
}

static void icon_gallery(int cx, int cy, uint16_t col) {
    sh_rrect(cx - 12, cy - 10, 24, 20, 4, COL_INSET, 1, col, 2);
    sh_circle(cx - 5, cy - 3, 2, col);
    /* Crisp mountain silhouette */
    for (int i = 0; i < 8; i++) {
        sh_fill_rect(cx - 8 + i, cy + 7 - i / 2, 1, i / 2 + 1, col);
        sh_fill_rect(cx + i, cy + 7 - (7 - i), 1, (7 - i) + 1, col);
    }
}

static void icon_console(int cx, int cy, uint16_t col) {
    sh_rrect(cx - 12, cy - 10, 24, 20, 4, COL_INSET, 1, col, 2);
    sh_text(F_MONO_13, cx - 8, cy + 4, ">_", col);
}

static void icon_disk(int cx, int cy, uint16_t col) {
    sh_rrect(cx - 10, cy - 10, 20, 20, 3, COL_INSET, 1, col, 2);
    sh_fill_rect(cx - 5, cy - 10, 10, 7, col);
    sh_rrect(cx - 6, cy + 1, 12, 7, 2, COL_INSET, 1, col, 1);
}

static void icon_restart(int cx, int cy, uint16_t col) {
    sh_ring_arc(cx, cy, 8.5f, 2.2f, -60.0f, 240.0f, col);
    sh_fill_rect(cx + 4, cy - 10, 6, 2, col);
    sh_fill_rect(cx + 8, cy - 10, 2, 6, col);
}

static void icon_power(int cx, int cy, uint16_t col) {
    sh_ring_arc(cx, cy + 1, 8.5f, 2.2f, -55.0f, 235.0f, col);
    sh_fill_rect(cx - 1, cy - 10, 2, 10, col);
}

static void icon_ascii(int cx, int cy, uint16_t col) {
    /* Crisp 4-point star + tiny dot sparkle for ASCII Magic Screensaver */
    sh_fill_rect(cx - 1, cy - 10, 2, 20, col);
    sh_fill_rect(cx - 10, cy - 1, 20, 2, col);
    sh_fill_rect(cx - 4, cy - 4, 8, 8, col);
    sh_circle(cx + 8, cy - 7, 2, col);
    sh_circle(cx - 8, cy + 7, 2, col);
}

static void icon_music(int cx, int cy, uint16_t col) {
    /* Crisp beamed eighth note for NetEase Cloud 1984 */
    sh_fill_rect(cx - 5, cy - 8, 12, 3, col);
    sh_fill_rect(cx - 5, cy - 6, 2, 12, col);
    sh_fill_rect(cx + 5, cy - 6, 2, 10, col);
    sh_circle(cx - 7, cy + 6, 3, col);
    sh_circle(cx + 3, cy + 4, 3, col);
}

static void icon_bili(int cx, int cy, uint16_t col) {
    /* Crisp Bilibili Little TV icon */
    sh_fill_rect(cx - 5, cy - 9, 2, 3, col);
    sh_fill_rect(cx + 3, cy - 9, 2, 3, col);
    sh_rrect(cx - 10, cy - 6, 20, 14, 3, COL_INSET, 1, col, 2);
    sh_fill_rect(cx - 5, cy - 1, 3, 2, col);
    sh_fill_rect(cx + 2, cy - 1, 3, 2, col);
}

/* --- System Telemetry & Wi-Fi State --- */
typedef struct {
    int bat_pct;
    int ac_online;
    char bat_status[24];
    int mem_used_mb;
    int mem_total_mb;
    float disk_used_gb;
    float disk_total_gb;
    int disk_pct;
    float load1;
    long uptime_s;
    char wifi_state[24];
    char wifi_ssid[64];
    char wifi_ip[32];
    int wifi_rssi;
} HostTelem;

static HostTelem telem;

#define MAX_WIFI_NETS 24
typedef struct {
    int rssi;
    char sec[16];
    int is_cur;
    int is_saved;
    char ssid[64];
} WifiNet;

static WifiNet wifi_nets[MAX_WIFI_NETS];
static int num_wifi_nets = 0;
static int wifi_sel = 0;
static int wifi_scroll = 0;
static int wifi_pw_open = 0;
static char wifi_pw_ssid[64] = "";
static char wifi_pw_sec[16] = "";
static int wifi_pw_saved = 0;
static char wifi_pw_buf[68] = "";
static int wifi_pw_len = 0;
static int wifi_pw_show = 0;
static int wifi_shift = 0;
static char wifi_msg[128] = "";
static int wifi_msg_err = 0;

/* --- Screenshot Manager State --- */
#define MAX_SHOTS 64
#define SHOT_PREV_W 560
#define SHOT_PREV_H 420

typedef struct {
    char name[64];
    char path[256];
    long size_kb;
} ShotEntry;

static ShotEntry shot_list[MAX_SHOTS];
static int num_shots = 0;
static int shot_sel = 0;
static uint16_t shot_prev_fb[SHOT_PREV_W * SHOT_PREV_H];
static int shot_prev_valid = 0;
static char shot_prev_loaded[64] = "";
static char shot_msg[128] = "";
static pid_t share_pid = -1;

/* --- Handheld Games (GB / GBC / GBA) State --- */
#define MAX_ROMS 128
typedef struct {
    char name[128];
    char title[128];
    char path[256];
    char ext[8];     /* "GB", "GBC", "GBA" */
    long size_kb;
    int has_sav;
    int has_state;
} RomEntry;

static RomEntry rom_list[MAX_ROMS];
static int num_roms = 0;
static int rom_sel = 0;
static int rom_scroll = 0;
static char rom_msg[128] = "";

/* Async subprocess pipe for wifi scan / connect */
static pid_t async_pid = -1;
static int async_fd = -1;
static int async_kind = 0; /* 1=scan, 2=connect */
static char async_out[4096];
static int async_len = 0;

/* Center stage modes */
enum {
    VIEW_OVERVIEW = 0,
    VIEW_GAMES,
    VIEW_SHOTS,
    VIEW_WIFI,
    VIEW_CONFIRM
};
static int cur_view = VIEW_OVERVIEW;
/* Gamepad focus in Overview: 0=Mac Stage, 1..5=Left/Host cards, 6..8=Power cards, 9=Bright, 10=Volume */
static int ov_focus = 1;
static int conf_focus = 1; /* 0=Cancel, 1=Confirm */

/* Confirmation dialog state */
enum {
    CONF_NONE = 0,
    CONF_EXIT_CONSOLE,
    CONF_RESTORE_DISK,
    CONF_REBOOT,
    CONF_POWEROFF
};
static int conf_action = CONF_NONE;
static char conf_title[96] = "";
static char conf_desc1[128] = "";
static char conf_desc2[128] = "";

static char host_status_msg[128] = "";
static uint64_t host_status_until = 0;

/* --- Helpers --- */
static int read_int_file(const char *path, int fallback) {
    FILE *f = fopen(path, "r");
    if (!f) return fallback;
    int v = fallback;
    if (fscanf(f, "%d", &v) != 1) v = fallback;
    fclose(f);
    return v;
}

static void read_str_file(const char *path, char *buf, size_t sz, const char *fallback) {
    FILE *f = fopen(path, "r");
    if (!f) { snprintf(buf, sz, "%s", fallback); return; }
    if (!fgets(buf, (int)sz, f)) snprintf(buf, sz, "%s", fallback);
    fclose(f);
    size_t n = strlen(buf);
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = '\0';
}

/* Decode wpa_cli \xNN escapes for Chinese SSIDs */
static void unescape_wpa_ssid(const char *in, char *out, size_t sz) {
    size_t o = 0;
    for (size_t i = 0; in[i] && o + 1 < sz; ) {
        if (in[i] == '\\' && in[i + 1] == 'x' && isxdigit((unsigned char)in[i + 2]) && isxdigit((unsigned char)in[i + 3])) {
            char hx[3] = { in[i + 2], in[i + 3], 0 };
            out[o++] = (char)strtol(hx, NULL, 16);
            i += 4;
        } else {
            out[o++] = in[i++];
        }
    }
    out[o] = '\0';
}

static void refresh_shots_list(void) {
    num_shots = 0;
    DIR *dir = opendir(SHOTS_DIR);
    if (!dir) return;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL && num_shots < MAX_SHOTS) {
        size_t l = strlen(de->d_name);
        if (l > 4 && strcmp(de->d_name + l - 4, ".png") == 0) {
            ShotEntry *e = &shot_list[num_shots];
            snprintf(e->name, sizeof(e->name), "%s", de->d_name);
            snprintf(e->path, sizeof(e->path), "%s/%s", SHOTS_DIR, de->d_name);
            struct stat st;
            if (stat(e->path, &st) == 0) e->size_kb = (long)((st.st_size + 512) / 1024);
            else e->size_kb = 0;
            if (e->size_kb < 1) e->size_kb = 1;
            num_shots++;
        }
    }
    closedir(dir);

    /* Sort descending (newest first) */
    for (int i = 0; i < num_shots; i++) {
        for (int j = i + 1; j < num_shots; j++) {
            if (strcmp(shot_list[i].name, shot_list[j].name) < 0) {
                ShotEntry tmp = shot_list[i];
                shot_list[i] = shot_list[j];
                shot_list[j] = tmp;
            }
        }
    }
    if (shot_sel >= num_shots) shot_sel = (num_shots > 0) ? (num_shots - 1) : 0;
    if (shot_sel < 0) shot_sel = 0;
}

static void refresh_roms_list(void) {
    num_roms = 0;
    DIR *dir = opendir(ROMS_DIR);
    if (!dir) return;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL && num_roms < MAX_ROMS) {
        const char *nm = de->d_name;
        size_t nl = strlen(nm);
        const char *ext = NULL;
        size_t tlen = 0;
        if (nl > 7 && strcasecmp(nm + nl - 7, ".p8.png") == 0) {
            ext = "P8";
            tlen = nl - 7;
        } else if (nl > 3 && strcasecmp(nm + nl - 3, ".p8") == 0) {
            ext = "P8";
            tlen = nl - 3;
        } else {
            const char *dot = strrchr(nm, '.');
            if (!dot) continue;
            if (strcasecmp(dot, ".gb") == 0) ext = "GB";
            else if (strcasecmp(dot, ".gbc") == 0) ext = "GBC";
            else if (strcasecmp(dot, ".gba") == 0) ext = "GBA";
            else continue;
            tlen = (size_t)(dot - nm);
        }

        RomEntry *e = &rom_list[num_roms];
        snprintf(e->name, sizeof(e->name), "%s", nm);
        snprintf(e->path, sizeof(e->path), "%s/%s", ROMS_DIR, nm);
        snprintf(e->ext, sizeof(e->ext), "%s", ext);

        /* Clean title without extension */
        if (tlen >= sizeof(e->title)) tlen = sizeof(e->title) - 1;
        memcpy(e->title, nm, tlen);
        e->title[tlen] = '\0';
        for (size_t k = 0; k < tlen; k++) {
            if (e->title[k] == '_') e->title[k] = ' ';
        }

        struct stat st;
        if (stat(e->path, &st) == 0 && S_ISREG(st.st_mode)) {
            e->size_kb = (long)((st.st_size + 512) / 1024);
            if (e->size_kb < 1) e->size_kb = 1;
        } else {
            continue;
        }

        char base[128], pbuf[288];
        memcpy(base, nm, tlen);
        base[tlen] = '\0';
        snprintf(pbuf, sizeof(pbuf), "%s/%s.sav", SAVES_DIR, base);
        e->has_sav = (access(pbuf, R_OK) == 0);
        snprintf(pbuf, sizeof(pbuf), "%s/%s.state", SAVES_DIR, base);
        e->has_state = (access(pbuf, R_OK) == 0);

        num_roms++;
    }
    closedir(dir);

    /* Sort by platform (P8, GB/GBC, GBA) then alphabetically */
    for (int i = 0; i < num_roms; i++) {
        for (int j = i + 1; j < num_roms; j++) {
            int pi = (strcmp(rom_list[i].ext, "P8") == 0) ? 0 : ((strcmp(rom_list[i].ext, "GBA") == 0) ? 2 : 1);
            int pj = (strcmp(rom_list[j].ext, "P8") == 0) ? 0 : ((strcmp(rom_list[j].ext, "GBA") == 0) ? 2 : 1);
            int cmp = (pi != pj) ? (pi - pj) : strcasecmp(rom_list[i].name, rom_list[j].name);
            if (cmp > 0) {
                RomEntry tmp = rom_list[i];
                rom_list[i] = rom_list[j];
                rom_list[j] = tmp;
            }
        }
    }
    if (rom_sel >= num_roms) rom_sel = (num_roms > 0) ? (num_roms - 1) : 0;
    if (rom_sel < 0) rom_sel = 0;
    if (rom_scroll > rom_sel) rom_scroll = rom_sel;
}

static void load_shot_preview(int idx) {
    if (idx < 0 || idx >= num_shots) {
        shot_prev_valid = 0;
        shot_prev_loaded[0] = '\0';
        return;
    }
    if (shot_prev_valid && strcmp(shot_prev_loaded, shot_list[idx].name) == 0) return;

    FILE *fp = fopen(shot_list[idx].path, "rb");
    if (!fp) { shot_prev_valid = 0; return; }

    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    png_infop info = png ? png_create_info_struct(png) : NULL;
    if (!png || !info || setjmp(png_jmpbuf(png))) {
        if (png) png_destroy_read_struct(&png, info ? &info : NULL, NULL);
        fclose(fp);
        shot_prev_valid = 0;
        return;
    }
    png_init_io(png, fp);
    png_read_info(png, info);

    png_uint_32 pw = png_get_image_width(png, info);
    png_uint_32 ph = png_get_image_height(png, info);
    png_byte color_type = png_get_color_type(png, info);
    png_byte bit_depth = png_get_bit_depth(png, info);

    if (bit_depth == 16) png_set_strip_16(png);
    if (color_type == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8) png_set_expand_gray_1_2_4_to_8(png);
    if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA) png_set_gray_to_rgb(png);
    if (color_type & PNG_COLOR_MASK_ALPHA) png_set_strip_alpha(png);
    png_read_update_info(png, info);

    size_t rowbytes = png_get_rowbytes(png, info);
    uint8_t *rowbuf = (uint8_t *)malloc(rowbytes);
    if (!rowbuf || pw == 0 || ph == 0) {
        free(rowbuf);
        png_destroy_read_struct(&png, &info, NULL);
        fclose(fp);
        shot_prev_valid = 0;
        return;
    }

    int next_dy = 0;
    for (png_uint_32 sy = 0; sy < ph; sy++) {
        png_read_row(png, rowbuf, NULL);
        while (next_dy < SHOT_PREV_H && ((png_uint_32)next_dy * ph) / SHOT_PREV_H == sy) {
            uint16_t *dst = shot_prev_fb + next_dy * SHOT_PREV_W;
            for (int dx = 0; dx < SHOT_PREV_W; dx++) {
                png_uint_32 sx = ((png_uint_32)dx * pw) / SHOT_PREV_W;
                const uint8_t *p = rowbuf + sx * 3;
                dst[dx] = rgb565(p[0], p[1], p[2]);
            }
            next_dy++;
        }
    }
    free(rowbuf);
    png_destroy_read_struct(&png, &info, NULL);
    fclose(fp);
    snprintf(shot_prev_loaded, sizeof(shot_prev_loaded), "%s", shot_list[idx].name);
    shot_prev_valid = 1;
}

/* Save current paused 1984 Mac screen (600x450 -> exact 2x 1200x900 lossless PNG) */
static void save_mac_thumb_as_png(void) {
    if (!mac_thumb_valid) return;
    mkdir(SHOTS_DIR, 0755);
    time_t tt = time(NULL);
    struct tm *tm = localtime(&tt);
    char fname[64], fpath[256];
    snprintf(fname, sizeof(fname), "mac_%04d%02d%02d_%02d%02d%02d.png",
             tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday,
             tm->tm_hour, tm->tm_min, tm->tm_sec);
    snprintf(fpath, sizeof(fpath), "%s/%s", SHOTS_DIR, fname);

    FILE *fp = fopen(fpath, "wb");
    if (!fp) { snprintf(shot_msg, sizeof(shot_msg), "保存截屏失败"); return; }
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    png_infop info = png ? png_create_info_struct(png) : NULL;
    if (!png || !info || setjmp(png_jmpbuf(png))) {
        if (png) png_destroy_write_struct(&png, info ? &info : NULL);
        fclose(fp);
        snprintf(shot_msg, sizeof(shot_msg), "PNG 编码失败");
        return;
    }
    png_init_io(png, fp);
    png_set_IHDR(png, info, 1200, 900, 8, PNG_COLOR_TYPE_RGB,
                 PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_set_compression_level(png, 3);
    png_write_info(png, info);

    uint8_t row[1200 * 3];
    for (int y = 0; y < 450; y++) {
        const uint16_t *src = mac_thumb + y * 600;
        uint8_t *dst = row;
        for (int x = 0; x < 600; x++) {
            uint16_t v = src[x];
            uint8_t r = (uint8_t)(((v >> 11) & 0x1F) * 255 / 31);
            uint8_t g = (uint8_t)(((v >> 5)  & 0x3F) * 255 / 63);
            uint8_t b = (uint8_t)((v         & 0x1F) * 255 / 31);
            *dst++ = r; *dst++ = g; *dst++ = b;
            *dst++ = r; *dst++ = g; *dst++ = b;
        }
        png_write_row(png, row);
        png_write_row(png, row);
    }
    png_write_end(png, NULL);
    png_destroy_write_struct(&png, &info);
    fclose(fp);

    shot_prev_loaded[0] = '\0';
    refresh_shots_list();
    shot_sel = 0;
    load_shot_preview(0);
    snprintf(shot_msg, sizeof(shot_msg), "已保存新截屏 %s", fname);
}

static void stop_share_server(void) {
    if (share_pid > 0) {
        kill(share_pid, SIGTERM);
        waitpid(share_pid, NULL, WNOHANG);
        share_pid = -1;
    }
}

static void toggle_share_server(void) {
    if (share_pid > 0) {
        stop_share_server();
        snprintf(shot_msg, sizeof(shot_msg), "已关闭手机局域网传图服务");
    } else {
        pid_t p = fork();
        if (p == 0) {
            int dn = open("/dev/null", O_RDWR);
            if (dn >= 0) { dup2(dn, 0); dup2(dn, 1); dup2(dn, 2); close(dn); }
            execl("/opt/mac/shots-share.py", "shots-share.py", (char *)NULL);
            _exit(127);
        }
        if (p > 0) {
            share_pid = p;
            if (telem.wifi_ip[0]) {
                snprintf(shot_msg, sizeof(shot_msg), "手机浏览器访问 http://%s:8080", telem.wifi_ip);
            } else {
                snprintf(shot_msg, sizeof(shot_msg), "已启动传图服务（请先连接 Wi-Fi）");
            }
        }
    }
}

static void refresh_telem_fast(void) {
    telem.bat_pct = read_int_file("/sys/class/power_supply/olpc_battery/capacity", 0);
    telem.ac_online = read_int_file("/sys/class/power_supply/olpc_ac/online", 0);
    read_str_file("/sys/class/power_supply/olpc_battery/status", telem.bat_status, sizeof(telem.bat_status), "Unknown");

    FILE *mf = fopen("/proc/meminfo", "r");
    if (mf) {
        long total = 0, avail = 0;
        char line[128];
        while (fgets(line, sizeof(line), mf)) {
            if (strncmp(line, "MemTotal:", 9) == 0) sscanf(line + 9, "%ld", &total);
            else if (strncmp(line, "MemAvailable:", 13) == 0) sscanf(line + 13, "%ld", &avail);
        }
        fclose(mf);
        telem.mem_total_mb = (int)(total / 1024);
        telem.mem_used_mb = (int)((total - avail) / 1024);
        if (telem.mem_used_mb < 0) telem.mem_used_mb = 0;
    }

    struct statvfs sv;
    if (statvfs("/", &sv) == 0 && sv.f_blocks > 0) {
        double tot = (double)sv.f_blocks * (double)sv.f_frsize;
        double fre = (double)sv.f_bavail * (double)sv.f_frsize;
        double usd = tot - fre;
        telem.disk_total_gb = (float)(tot / (1024.0 * 1024.0 * 1024.0));
        telem.disk_used_gb = (float)(usd / (1024.0 * 1024.0 * 1024.0));
        telem.disk_pct = (int)((usd * 100.0) / tot + 0.5);
    }

    struct sysinfo si;
    if (sysinfo(&si) == 0) {
        telem.uptime_s = si.uptime;
        telem.load1 = (float)si.loads[0] / 65536.0f;
    }

    char new_ip[32] = "";
    int sfd = socket(AF_INET, SOCK_DGRAM, 0);
    if (sfd >= 0) {
        struct ifreq ifr;
        memset(&ifr, 0, sizeof(ifr));
        strncpy(ifr.ifr_name, "wlan0", IFNAMSIZ - 1);
        if (ioctl(sfd, SIOCGIFADDR, &ifr) == 0) {
            struct sockaddr_in *sin = (struct sockaddr_in *)&ifr.ifr_addr;
            inet_ntop(AF_INET, &sin->sin_addr, new_ip, sizeof(new_ip));
        }
        close(sfd);
    }
    if (new_ip[0]) snprintf(telem.wifi_ip, sizeof(telem.wifi_ip), "%s", new_ip);
}

static void refresh_telem_wifi(void) {
    char new_ip[32] = "";
    int sfd = socket(AF_INET, SOCK_DGRAM, 0);
    if (sfd >= 0) {
        struct ifreq ifr;
        memset(&ifr, 0, sizeof(ifr));
        strncpy(ifr.ifr_name, "wlan0", IFNAMSIZ - 1);
        if (ioctl(sfd, SIOCGIFADDR, &ifr) == 0) {
            struct sockaddr_in *sin = (struct sockaddr_in *)&ifr.ifr_addr;
            inet_ntop(AF_INET, &sin->sin_addr, new_ip, sizeof(new_ip));
        }
        close(sfd);
    }

    char new_state[24] = "";
    char new_ssid[64] = "";
    FILE *wf = popen("wpa_cli -i wlan0 status 2>/dev/null", "r");
    if (wf) {
        char line[256];
        while (fgets(line, sizeof(line), wf)) {
            size_t n = strlen(line);
            while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
            if (strncmp(line, "wpa_state=", 10) == 0)
                snprintf(new_state, sizeof(new_state), "%.23s", line + 10);
            else if (strncmp(line, "ssid=", 5) == 0)
                unescape_wpa_ssid(line + 5, new_ssid, sizeof(new_ssid));
            else if (strncmp(line, "ip_address=", 11) == 0 && !new_ip[0])
                snprintf(new_ip, sizeof(new_ip), "%.31s", line + 11);
        }
        pclose(wf);
    }
    if (new_state[0]) snprintf(telem.wifi_state, sizeof(telem.wifi_state), "%s", new_state);
    if (new_ssid[0] || strcmp(telem.wifi_state, "COMPLETED") != 0)
        snprintf(telem.wifi_ssid, sizeof(telem.wifi_ssid), "%s", new_ssid);
    if (new_ip[0] || strcmp(telem.wifi_state, "COMPLETED") != 0)
        snprintf(telem.wifi_ip, sizeof(telem.wifi_ip), "%s", new_ip);
    telem.wifi_rssi = -100;
    if (strcmp(telem.wifi_state, "COMPLETED") == 0) {
        telem.wifi_rssi = -55;
        FILE *sf = popen("wpa_cli -i wlan0 signal_poll 2>/dev/null", "r");
        if (sf) {
            char line[128];
            while (fgets(line, sizeof(line), sf)) {
                if (strncmp(line, "RSSI=", 5) == 0) telem.wifi_rssi = atoi(line + 5);
            }
            pclose(sf);
        }
    }
}

static void refresh_telem(void) {
    refresh_telem_fast();
    refresh_telem_wifi();
    refresh_shots_list();
}

static int rssi_to_bars(int rssi) {
    if (rssi <= -95) return 0;
    if (rssi >= -60) return 3;
    if (rssi >= -75) return 2;
    return 1;
}

static const char *bat_status_cn(const char *st, int ac) {
    if (ac) {
        if (strcmp(st, "Full") == 0) return "已充满 (电源)";
        return "充电中";
    }
    if (strcmp(st, "Discharging") == 0) return "电池供电";
    if (strcmp(st, "Full") == 0) return "电量已满";
    return "电池";
}

/* Precompute 5->7 bilinear upscale once on capture (zero per-pixel divisions!) */
static void build_mac_stage_cache(void) {
    static int lut_ready = 0;
    static uint16_t x0_lut[840], x1_lut[840];
    static uint8_t wx_lut[840];
    if (!lut_ready) {
        for (int dx = 0; dx < 840; dx++) {
            int fp = dx * 5;
            int sx0 = fp / 7;
            x0_lut[dx] = (uint16_t)sx0;
            x1_lut[dx] = (uint16_t)((sx0 + 1 < 600) ? (sx0 + 1) : 599);
            wx_lut[dx] = (uint8_t)(fp - sx0 * 7); /* 0..6 */
        }
        lut_ready = 1;
    }
    for (int dy = 0; dy < 630; dy++) {
        int sy_fp = dy * 5;
        int sy0 = sy_fp / 7;
        int wy = sy_fp - sy0 * 7;
        int sy1 = (sy0 + 1 < 450) ? (sy0 + 1) : 449;
        int iwy = 7 - wy;
        const uint16_t *r0 = mac_thumb + sy0 * 600;
        const uint16_t *r1 = mac_thumb + sy1 * 600;
        uint16_t *dst = mac_stage_fb + dy * 840;
        for (int dx = 0; dx < 840; dx++) {
            int s0 = x0_lut[dx], s1 = x1_lut[dx], wx = wx_lut[dx];
            int iwx = 7 - wx;
            int g00 = (r0[s0] >> 5) & 0x3F;
            int g01 = (r0[s1] >> 5) & 0x3F;
            int g10 = (r1[s0] >> 5) & 0x3F;
            int g11 = (r1[s1] >> 5) & 0x3F;
            int sum = (g00 * iwx + g01 * wx) * iwy + (g10 * iwx + g11 * wx) * wy;
            /* Fast exact approximation of (sum + 24) / 49 using multiply-shift (0 divisions!) */
            int g6 = ((sum + 24) * 1337) >> 16;
            if (g6 > 63) g6 = 63;
            int rb5 = g6 >> 1;
            dst[dx] = (uint16_t)((rb5 << 11) | (g6 << 5) | rb5);
        }
    }
    mac_stage_valid = 1;
}

/* Capture live 1200x900 RGB565 screen from /dev/fb0 -> crisp 1:1 600x450 via strided mmap (only reads even rows!) */
static void capture_mac_thumb_raw(void) {
    int fd = open("/dev/fb0", O_RDONLY);
    if (fd < 0) { mac_thumb_valid = 0; mac_stage_valid = 0; return; }
    size_t fb_sz = (size_t)SH_W * (size_t)SH_H * sizeof(uint16_t);
    uint16_t *fb = (uint16_t *)mmap(NULL, fb_sz, PROT_READ, MAP_SHARED, fd, 0);
    if (fb != MAP_FAILED) {
        for (int y = 0; y < 450; y++) {
            const uint32_t *s32 = (const uint32_t *)(fb + (y * 2) * SH_W);
            uint16_t *dst = mac_thumb + y * 600;
            for (int x = 0; x < 600; x++) dst[x] = (uint16_t)(s32[x] & 0xFFFF);
        }
        munmap(fb, fb_sz);
    } else {
        static uint16_t raw_row[SH_W * 2];
        for (int y = 0; y < 450; y++) {
            ssize_t n = read(fd, raw_row, sizeof(raw_row));
            if (n != (ssize_t)sizeof(raw_row)) break;
            uint16_t *dst = mac_thumb + y * 600;
            for (int x = 0; x < 600; x++) dst[x] = raw_row[x * 2];
        }
    }
    close(fd);
    mac_thumb_valid = 1;
    mac_stage_valid = 0;
}

static void capture_mac_thumb(void) {
    capture_mac_thumb_raw();
    if (mac_thumb_valid) build_mac_stage_cache();
}

const uint16_t *shell_get_mac_thumb(void) {
    return mac_thumb_valid ? mac_thumb : NULL;
}

const uint16_t *shell_capture_mac_thumb(void) {
    capture_mac_thumb_raw();
    return mac_thumb_valid ? mac_thumb : NULL;
}

/* --- Async Wi-Fi Runner --- */
static void async_cancel(void) {
    if (async_fd >= 0) { close(async_fd); async_fd = -1; }
    if (async_pid > 0) {
        kill(async_pid, SIGTERM);
        waitpid(async_pid, NULL, WNOHANG);
        async_pid = -1;
    }
    async_kind = 0;
    async_len = 0;
}

static void start_wifi_scan(void) {
    async_cancel();
    int pfd[2];
    if (pipe(pfd) != 0) return;
    pid_t p = fork();
    if (p == 0) {
        close(pfd[0]);
        dup2(pfd[1], 1);
        close(pfd[1]);
        execl("/opt/mac/wifi-ctl.py", "wifi-ctl.py", "scan", (char *)NULL);
        _exit(127);
    }
    close(pfd[1]);
    fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    async_fd = pfd[0];
    async_pid = p;
    async_kind = 1;
    async_len = 0;
    async_out[0] = '\0';
    snprintf(wifi_msg, sizeof(wifi_msg), "正在扫描附近的 2.4 GHz Wi-Fi 热点...");
    wifi_msg_err = 0;
}

static void start_wifi_connect(const char *ssid, const char *psk) {
    async_cancel();
    int pfd[2];
    if (pipe(pfd) != 0) return;
    pid_t p = fork();
    if (p == 0) {
        close(pfd[0]);
        dup2(pfd[1], 1);
        close(pfd[1]);
        execl("/opt/mac/wifi-ctl.py", "wifi-ctl.py", "connect", ssid, psk, (char *)NULL);
        _exit(127);
    }
    close(pfd[1]);
    fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    async_fd = pfd[0];
    async_pid = p;
    async_kind = 2;
    async_len = 0;
    async_out[0] = '\0';
    snprintf(wifi_msg, sizeof(wifi_msg), "正在连接到 %.48s ...", ssid);
    wifi_msg_err = 0;
}

static void parse_wifi_scan_output(void) {
    num_wifi_nets = 0;
    char *p = async_out;
    while (*p && num_wifi_nets < MAX_WIFI_NETS) {
        char *eol = strchr(p, '\n');
        if (eol) *eol = '\0';
        char *t1 = strchr(p, '\t');
        char *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
        char *t3 = t2 ? strchr(t2 + 1, '\t') : NULL;
        char *t4 = t3 ? strchr(t3 + 1, '\t') : NULL;
        if (t1 && t2 && t3 && t4) {
            *t1++ = '\0'; *t2++ = '\0'; *t3++ = '\0'; *t4++ = '\0';
            WifiNet *w = &wifi_nets[num_wifi_nets++];
            w->rssi = atoi(p);
            snprintf(w->sec, sizeof(w->sec), "%s", t1);
            w->is_cur = atoi(t2);
            w->is_saved = atoi(t3);
            snprintf(w->ssid, sizeof(w->ssid), "%s", t4);
        }
        if (!eol) break;
        p = eol + 1;
    }
    if (wifi_sel >= num_wifi_nets) wifi_sel = num_wifi_nets > 0 ? num_wifi_nets - 1 : 0;
    if (num_wifi_nets == 0) {
        snprintf(wifi_msg, sizeof(wifi_msg), "未发现热点，请点击右上角重新扫描");
    } else {
        snprintf(wifi_msg, sizeof(wifi_msg), "共发现 %d 个热点，点击任意热点即可连接", num_wifi_nets);
    }
    wifi_msg_err = 0;
}

static void shell_draw(void);

static void poll_async(void) {
    if (async_fd < 0) return;
    char tmp[512];
    ssize_t n;
    while ((n = read(async_fd, tmp, sizeof(tmp))) > 0) {
        int room = (int)sizeof(async_out) - 1 - async_len;
        if (room > 0) {
            int cp = (n < room) ? (int)n : room;
            memcpy(async_out + async_len, tmp, (size_t)cp);
            async_len += cp;
            async_out[async_len] = '\0';
        }
    }
    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
        close(async_fd);
        async_fd = -1;
        if (async_pid > 0) {
            waitpid(async_pid, NULL, 0);
            async_pid = -1;
        }
        int kind = async_kind;
        async_kind = 0;
        if (kind == 1) {
            parse_wifi_scan_output();
            refresh_telem();
        } else if (kind == 2) {
            while (async_len > 0 && (async_out[async_len - 1] == '\n' || async_out[async_len - 1] == '\r'))
                async_out[--async_len] = '\0';
            if (strncmp(async_out, "OK\t", 3) == 0) {
                snprintf(wifi_msg, sizeof(wifi_msg), "连接成功！IP: %.40s", async_out + 3);
                wifi_msg_err = 0;
                wifi_pw_open = 0;
                refresh_telem();
                start_wifi_scan();
            } else {
                const char *err = (strncmp(async_out, "ERR\t", 4) == 0) ? (async_out + 4) : "连接失败";
                snprintf(wifi_msg, sizeof(wifi_msg), "%.100s", err);
                wifi_msg_err = 1;
            }
        }
        if (is_open) shell_draw();
    }
}

/* --- Interactive Layout Geometry --- */
typedef struct { int x, y, w, h; } Rect;

static inline int pt_in(int px, int py, Rect r) {
    return px >= r.x && px < r.x + r.w && py >= r.y && py < r.y + r.h;
}

static const Rect R_TOP_WIFI    = { 728,  10, 206, 36 };
/* Right modern control rail (x=896, w=284) */
static const Rect R_LEFT_CARDS[5] = {
    { 896, 212, 284,  64 }, /* 1: 掌机游戏 */
    { 896, 284, 284,  64 }, /* 2: 截屏管理 */
    { 896, 356, 284,  64 }, /* 3: Wi-Fi 网络 */
    { 896, 428, 284,  64 }, /* 4: 退出到终端 */
    { 896, 500, 284,  64 }, /* 5: 恢复游戏盘 */
};
static const Rect R_RIGHT_CARDS[3] = {
    { 896, 576, 284,  54 }, /* 6: ASCII 屏保 */
    { 896, 638, 138,  58 }, /* 7: 重启 Mac */
    {1042, 638, 138,  58 }, /* 8: 安全关机 */
};
static const Rect R_MUSIC_CARD    = { 896, 704, 138,  48 }; /* 9/M: 1984 网易云 */
static const Rect R_BILI_CARD     = {1042, 704, 138,  48 }; /* 0/B: Bili 1984 */
/* Huge Hero Macintosh Stage (860x684 -> 840x630 live Mac screen, ~2x larger area!) */
static const Rect R_MAC_STAGE   = {  20,  68, 860, 684 };
/* Bottom Modern Hardware Dock (y=766, h=92) */
static const Rect R_HW_BRIGHT_M = { 340, 810,  58,  34 };
static const Rect R_HW_BRIGHT_P = { 406, 810,  58,  34 };
static const Rect R_HW_EPAPER   = { 474, 810, 102,  34 };
static const Rect R_HW_VOL_M    = { 928, 810,  58,  34 };
static const Rect R_HW_VOL_P    = { 994, 810,  58,  34 };
static const Rect R_HW_MUTE     = {1062, 810, 102,  34 };

/* Handheld Games manager rects (inside Hero Stage x=20..880, y=68..752) */
static const Rect R_GAME_REFRESH = { 662,  82, 104,  34 };
static const Rect R_GAME_BACK    = { 776,  82,  88,  34 };
static const Rect R_GAME_PLAY    = {  36, 594, 280,  40 };
static const Rect R_GAME_UPLOAD  = { 328, 594, 280,  40 };
static const Rect R_GAME_DEL     = { 620, 594, 244,  40 };

/* Screenshot manager rects */
static const Rect R_SHOT_SNAP   = { 662,  82, 104,  34 };
static const Rect R_SHOT_BACK   = { 776,  82,  88,  34 };
static const Rect R_SHOT_PREV   = {  36, 600, 168,  38 };
static const Rect R_SHOT_NEXT   = { 216, 600, 168,  38 };
static const Rect R_SHOT_SHARE  = { 400, 600, 260,  38 };
static const Rect R_SHOT_DEL    = { 672, 600, 192,  38 };

/* Wi-Fi sub-view rects */
static const Rect R_WIFI_RESCAN = { 664,  82, 102,  34 };
static const Rect R_WIFI_BACK   = { 776,  82,  88,  34 };
static const Rect R_WIFI_SHOW   = { 764, 624,  92,  36 };
static const Rect R_WIFI_CANCEL = { 628, 690, 106,  38 };
static const Rect R_WIFI_CONN   = { 746, 690, 110,  38 };

/* Confirmation dialog rects (centered over Hero Stage) */
static const Rect R_CONF_CANCEL = { 398, 474, 140,  42 };
static const Rect R_CONF_OK     = { 554, 474, 152,  42 };

/* --- Renderers --- */
static void draw_topbar(void) {
    sh_fill_rect(0, 0, SH_W, 56, COL_TOPBAR);
    sh_fill_rect(0, 55, SH_W, 1, COL_BORDER);

    /* Left: Brand & Host IP */
    sh_rrect(20, 13, 68, 30, 7, COL_SKY_DIM, 1, COL_SKY, 1);
    sh_text_center(F_BOLD_13, 20, 68, 33, "LINUX", COL_SKY);
    sh_text(F_BOLD_18, 100, 35, "XO-1 宿主机", COL_TEXT);

    sh_fill_rect(220, 18, 1, 20, COL_BORDER);
    sh_circle(238, 28, 4, telem.wifi_ip[0] ? COL_EMERALD : COL_TEXT_MUTED);
    char ipbuf[64];
    snprintf(ipbuf, sizeof(ipbuf), "%s", telem.wifi_ip[0] ? telem.wifi_ip : "未获取 IP");
    sh_text(F_MONO_13, 250, 33, ipbuf, COL_TEXT_SEC);
    if (telem.wifi_ip[0]) {
        int sx = 250 + sh_text_w(F_MONO_13, ipbuf) + 10;
        sh_rrect(sx, 17, 44, 22, 5, COL_EMERALD_DIM, 0, 0, 0);
        sh_text_center(F_BOLD_13, sx, 44, 32, "SSH", COL_EMERALD);
    }

    /* Right: Clock */
    time_t tt = time(NULL);
    struct tm *tm = localtime(&tt);
    static const char *wdays[7] = { "周日", "周一", "周二", "周三", "周四", "周五", "周六" };
    char tstr[16], dstr[32];
    snprintf(tstr, sizeof(tstr), "%02d:%02d", tm->tm_hour, tm->tm_min);
    snprintf(dstr, sizeof(dstr), "%d月%d日 %s", tm->tm_mon + 1, tm->tm_mday, wdays[tm->tm_wday % 7]);
    int tw = sh_text_w(F_BOLD_22, tstr);
    sh_text(F_BOLD_22, SH_W - 20 - tw, 29, tstr, COL_TEXT);
    int dw = sh_text_w(F_REG_13, dstr);
    sh_text(F_REG_13, SH_W - 20 - dw, 48, dstr, COL_TEXT_MUTED);

    /* Battery Pill */
    int right_edge = SH_W - 20 - (tw > dw ? tw : dw);
    int bx = right_edge - 142;
    sh_rrect(bx, 10, 126, 36, 10, COL_CARD, 1, COL_BORDER, 1);
    icon_battery(bx + 12, 20, telem.bat_pct, telem.ac_online);
    char btxt[24];
    snprintf(btxt, sizeof(btxt), "%d%%%s", telem.bat_pct, telem.ac_online ? "+" : "");
    sh_text(F_BOLD_15, bx + 50, 34, btxt, telem.ac_online ? COL_EMERALD : COL_TEXT);

    /* Wi-Fi Pill (clickable) */
    int w_ok = (strcmp(telem.wifi_state, "COMPLETED") == 0);
    int bars = w_ok ? rssi_to_bars(telem.wifi_rssi) : 0;
    uint16_t wbg = (cur_view == VIEW_WIFI) ? COL_SKY_DIM : COL_CARD;
    uint16_t wbd = (cur_view == VIEW_WIFI) ? COL_SKY : COL_BORDER;
    sh_rrect(R_TOP_WIFI.x, R_TOP_WIFI.y, R_TOP_WIFI.w, R_TOP_WIFI.h, 10, wbg, 1, wbd, 1);
    icon_wifi(R_TOP_WIFI.x + 22, R_TOP_WIFI.y + 18, bars, w_ok ? COL_EMERALD : COL_TEXT_MUTED);
    sh_text_clip(F_BOLD_13, R_TOP_WIFI.x + 42, R_TOP_WIFI.y + 23, R_TOP_WIFI.w - 52,
                 w_ok && telem.wifi_ssid[0] ? telem.wifi_ssid : "Wi-Fi 未连接",
                 w_ok ? COL_TEXT : COL_TEXT_SEC);
}

static void draw_action_card(Rect r, const char *num, const char *title, const char *sub,
                             uint16_t badge_bg, uint16_t accent, int active, int icon_id) {
    uint16_t bg = active ? COL_CARD_HI : COL_CARD;
    uint16_t bd = active ? COL_BORDER_HI : COL_BORDER;
    sh_rrect(r.x, r.y, r.w, r.h, 11, bg, 1, bd, active ? 2 : 1);

    /* Compact half-width button (e.g., Reboot / Poweroff side-by-side) */
    if (r.w < 180) {
        sh_rrect(r.x + 10, r.y + (r.h - 32) / 2, 32, 32, 8, badge_bg, 0, 0, 0);
        int icx = r.x + 26, icy = r.y + r.h / 2;
        if (icon_id == 6) icon_restart(icx, icy, accent);
        else if (icon_id == 8) icon_music(icx, icy, accent);
        else if (icon_id == 9) icon_bili(icx, icy, accent);
        else icon_power(icx, icy, accent);
        sh_rrect(r.x + r.w - 24, r.y + 8, 18, 18, 4, COL_INSET, 1, COL_BORDER, 1);
        sh_text_center(F_MONO_13, r.x + r.w - 24, 18, r.y + 22, num, COL_TEXT_MUTED);
        sh_text_clip(F_BOLD_13, r.x + 48, r.y + r.h / 2 + 6, r.w - 54, title, COL_TEXT);
        return;
    }

    int isz = (r.h >= 60) ? 38 : 34;
    int icx = r.x + 12 + isz / 2, icy = r.y + r.h / 2;
    sh_rrect(r.x + 12, r.y + (r.h - isz) / 2, isz, isz, 9, badge_bg, 0, 0, 0);
    switch (icon_id) {
        case 0: icon_gamepad(icx, icy, accent); break;
        case 1: icon_gallery(icx, icy, accent); break;
        case 2: icon_wifi(icx, icy, 3, accent); break;
        case 3: icon_console(icx, icy, accent); break;
        case 4: icon_disk(icx, icy, accent); break;
        case 5: icon_ascii(icx, icy, accent); break;
        case 6: icon_restart(icx, icy, accent); break;
        case 7: icon_power(icx, icy, accent); break;
        case 8: icon_music(icx, icy, accent); break;
    }

    /* Keycap shortcut badge top-right */
    sh_rrect(r.x + r.w - 30, r.y + 8, 20, 20, 5, COL_INSET, 1, COL_BORDER, 1);
    sh_text_center(F_MONO_13, r.x + r.w - 30, 20, r.y + 23, num, COL_TEXT_MUTED);

    /* Text */
    int tx = r.x + 12 + isz + 12;
    int ty1 = (r.h >= 60) ? (r.y + 28) : (r.y + 24);
    int ty2 = (r.h >= 60) ? (r.y + 49) : (r.y + 43);
    sh_text_clip(F_BOLD_15, tx, ty1, r.w - (tx - r.x) - 36, title, COL_TEXT);
    sh_text_clip(F_REG_13,  tx, ty2, r.w - (tx - r.x) - 12, sub,   COL_TEXT_SEC);
}

static void draw_telem_card(void) {
    /* Compact Live System Telemetry Card (x=896, y=68, w=284, h=134) */
    sh_fill_rect(896, 68, 284, 134, COL_BG);
    sh_rrect(896, 68, 284, 134, 12, COL_CARD, 1, COL_BORDER, 1);

    char buf[64];
    int mem_pct = (telem.mem_total_mb > 0) ? (telem.mem_used_mb * 100 / telem.mem_total_mb) : 0;
    sh_text(F_REG_13, 910, 92, "内存", COL_TEXT_SEC);
    snprintf(buf, sizeof(buf), "%d/%d MB", telem.mem_used_mb, telem.mem_total_mb);
    sh_text(F_MONO_13, 1166 - sh_text_w(F_MONO_13, buf), 92, buf, COL_TEXT);
    sh_progress(910, 100, 256, 7, mem_pct, COL_TRACK, mem_pct > 80 ? COL_AMBER : COL_SKY);

    sh_text(F_REG_13, 910, 128, "存储", COL_TEXT_SEC);
    snprintf(buf, sizeof(buf), "%.1f/%.1f GB", telem.disk_used_gb, telem.disk_total_gb);
    sh_text(F_MONO_13, 1166 - sh_text_w(F_MONO_13, buf), 128, buf, COL_TEXT);
    sh_progress(910, 136, 256, 7, telem.disk_pct, COL_TRACK, COL_INDIGO);

    sh_fill_rect(910, 152, 256, 1, COL_BORDER);

    snprintf(buf, sizeof(buf), "负载 %.2f", telem.load1);
    sh_text(F_REG_13, 910, 173, buf, COL_TEXT_SEC);
    if (strcmp(telem.wifi_state, "COMPLETED") == 0) snprintf(buf, sizeof(buf), "Wi-Fi %d dBm", telem.wifi_rssi);
    else snprintf(buf, sizeof(buf), "Wi-Fi 未连");
    sh_text(F_REG_13, 1166 - sh_text_w(F_REG_13, buf), 173, buf,
            strcmp(telem.wifi_state, "COMPLETED") == 0 ? COL_EMERALD : COL_TEXT_MUTED);

    long mins = telem.uptime_s / 60;
    if (mins >= 60) snprintf(buf, sizeof(buf), "运行 %ld时%ld分", mins / 60, mins % 60);
    else snprintf(buf, sizeof(buf), "运行 %ld分%ld秒", mins, telem.uptime_s % 60);
    sh_text(F_REG_13, 910, 193, buf, COL_TEXT_MUTED);
    const char *pstr = bat_status_cn(telem.bat_status, telem.ac_online);
    sh_text(F_REG_13, 1166 - sh_text_w(F_REG_13, pstr), 193, pstr, telem.ac_online ? COL_EMERALD : COL_TEXT_SEC);
}

static Rect draw_rail_card_by_id(int id) {
    char game_sub[48], shot_sub[48];
    const char *wsub = (strcmp(telem.wifi_state, "COMPLETED") == 0 && telem.wifi_ssid[0])
                       ? telem.wifi_ssid : "扫描并连接热点";
    switch (id) {
        case 1:
            if (num_roms > 0) snprintf(game_sub, sizeof(game_sub), "共 %d 款 · GB/GBA/P8", num_roms);
            else snprintf(game_sub, sizeof(game_sub), "GB / GBA / PICO-8");
            sh_fill_rect(R_LEFT_CARDS[0].x, R_LEFT_CARDS[0].y, R_LEFT_CARDS[0].w, R_LEFT_CARDS[0].h, COL_BG);
            draw_action_card(R_LEFT_CARDS[0], "1", "掌机游戏", game_sub, COL_INDIGO_DIM, COL_INDIGO,
                             cur_view == VIEW_GAMES || (cur_view == VIEW_OVERVIEW && ov_focus == 1), 0);
            return R_LEFT_CARDS[0];
        case 2:
            if (num_shots > 0) snprintf(shot_sub, sizeof(shot_sub), "共 %d 张 · 预览/传图", num_shots);
            else snprintf(shot_sub, sizeof(shot_sub), "按第4键截屏");
            sh_fill_rect(R_LEFT_CARDS[1].x, R_LEFT_CARDS[1].y, R_LEFT_CARDS[1].w, R_LEFT_CARDS[1].h, COL_BG);
            draw_action_card(R_LEFT_CARDS[1], "2", "截屏管理", shot_sub, COL_SKY_DIM, COL_SKY,
                             cur_view == VIEW_SHOTS || (cur_view == VIEW_OVERVIEW && ov_focus == 2), 1);
            return R_LEFT_CARDS[1];
        case 3:
            sh_fill_rect(R_LEFT_CARDS[2].x, R_LEFT_CARDS[2].y, R_LEFT_CARDS[2].w, R_LEFT_CARDS[2].h, COL_BG);
            draw_action_card(R_LEFT_CARDS[2], "3", "Wi-Fi 网络", wsub, COL_EMERALD_DIM, COL_EMERALD,
                             cur_view == VIEW_WIFI || (cur_view == VIEW_OVERVIEW && ov_focus == 3), 2);
            return R_LEFT_CARDS[2];
        case 4:
            sh_fill_rect(R_LEFT_CARDS[3].x, R_LEFT_CARDS[3].y, R_LEFT_CARDS[3].w, R_LEFT_CARDS[3].h, COL_BG);
            draw_action_card(R_LEFT_CARDS[3], "4", "退出到终端", "关闭 Mac 进入 tty1", COL_AMBER_DIM, COL_AMBER,
                             cur_view == VIEW_OVERVIEW && ov_focus == 4, 3);
            return R_LEFT_CARDS[3];
        case 5:
            sh_fill_rect(R_LEFT_CARDS[4].x, R_LEFT_CARDS[4].y, R_LEFT_CARDS[4].w, R_LEFT_CARDS[4].h, COL_BG);
            draw_action_card(R_LEFT_CARDS[4], "5", "恢复全部磁盘", "一键重置 5 张 Mac 盘", COL_SKY_DIM, COL_SKY,
                             cur_view == VIEW_OVERVIEW && ov_focus == 5, 4);
            return R_LEFT_CARDS[4];
        case 6:
            sh_fill_rect(R_RIGHT_CARDS[0].x, R_RIGHT_CARDS[0].y, R_RIGHT_CARDS[0].w, R_RIGHT_CARDS[0].h, COL_BG);
            draw_action_card(R_RIGHT_CARDS[0], "6", "ASCII 屏保", "734 动画 · 5分钟自动播", COL_INDIGO_DIM, COL_INDIGO,
                             cur_view == VIEW_OVERVIEW && ov_focus == 6, 5);
            return R_RIGHT_CARDS[0];
        case 7:
            sh_fill_rect(R_RIGHT_CARDS[1].x, R_RIGHT_CARDS[1].y, R_RIGHT_CARDS[1].w, R_RIGHT_CARDS[1].h, COL_BG);
            draw_action_card(R_RIGHT_CARDS[1], "7", "重启 Mac", "", COL_SKY_DIM, COL_SKY,
                             cur_view == VIEW_OVERVIEW && ov_focus == 7, 6);
            return R_RIGHT_CARDS[1];
        case 8:
            sh_fill_rect(R_RIGHT_CARDS[2].x, R_RIGHT_CARDS[2].y, R_RIGHT_CARDS[2].w, R_RIGHT_CARDS[2].h, COL_BG);
            draw_action_card(R_RIGHT_CARDS[2], "8", "安全关机", "", COL_ROSE_DIM, COL_ROSE,
                             cur_view == VIEW_OVERVIEW && ov_focus == 8, 7);
            return R_RIGHT_CARDS[2];
        default: { Rect z = {0,0,0,0}; return z; }
    }
}

static void draw_right_rail(void) {
    draw_telem_card();
    for (int id = 1; id <= 8; id++) draw_rail_card_by_id(id);
    /* Symmetrical 1984 NetEase Cloud & Bili 1984 Standalone Cards (y=704..752) */
    draw_action_card(R_MUSIC_CARD, "9", "网易云",   "", COL_ROSE_DIM, COL_ROSE, 0, 8);
    draw_action_card(R_BILI_CARD,  "0", "B站1984",  "", COL_SKY_DIM,  COL_SKY,  0, 9);
}

static void draw_hw_bright_card(void) {
    int bright = host_api.get_bright ? host_api.get_bright() : 10;
    int epaper = host_api.get_epaper ? host_api.get_epaper() : 0;
    int bfoc = (cur_view == VIEW_OVERVIEW && ov_focus == 9);
    sh_fill_rect(20, 766, 572, 92, COL_BG);
    sh_rrect(20, 766, 572, 92, 12, bfoc ? COL_CARD_HI : COL_CARD, 1, bfoc ? COL_BORDER_HI : COL_BORDER, bfoc ? 2 : 1);
    sh_text(F_BOLD_15, 36, 795, bfoc ? "屏幕背光（←/→调 · ✓电子纸）" : "屏幕背光", COL_TEXT);
    char bval[32];
    if (epaper) snprintf(bval, sizeof(bval), "电子纸模式");
    else snprintf(bval, sizeof(bval), "%d / 15", bright);
    sh_text(F_BOLD_13, 322 - sh_text_w(F_BOLD_13, bval), 795, bval, epaper ? COL_AMBER : COL_SKY);
    sh_progress(36, 818, 286, 12, epaper ? 0 : (bright * 100 / 15), COL_TRACK, COL_SKY);

    sh_rrect(R_HW_BRIGHT_M.x, R_HW_BRIGHT_M.y, R_HW_BRIGHT_M.w, R_HW_BRIGHT_M.h, 8, COL_INSET, 1, COL_BORDER, 1);
    sh_text_center(F_BOLD_18, R_HW_BRIGHT_M.x, R_HW_BRIGHT_M.w, R_HW_BRIGHT_M.y + 23, "-", COL_TEXT);
    sh_rrect(R_HW_BRIGHT_P.x, R_HW_BRIGHT_P.y, R_HW_BRIGHT_P.w, R_HW_BRIGHT_P.h, 8, COL_INSET, 1, COL_BORDER, 1);
    sh_text_center(F_BOLD_18, R_HW_BRIGHT_P.x, R_HW_BRIGHT_P.w, R_HW_BRIGHT_P.y + 23, "+", COL_TEXT);
    sh_rrect(R_HW_EPAPER.x, R_HW_EPAPER.y, R_HW_EPAPER.w, R_HW_EPAPER.h, 8,
             epaper ? COL_AMBER_DIM : COL_INSET, 1, epaper ? COL_AMBER : COL_BORDER, 1);
    sh_text_center(F_BOLD_13, R_HW_EPAPER.x, R_HW_EPAPER.w, R_HW_EPAPER.y + 22,
                   epaper ? "电子纸：开" : "电子纸模式", epaper ? COL_AMBER : COL_TEXT_SEC);
}

static void draw_hw_vol_card(void) {
    int vol    = host_api.get_volume ? host_api.get_volume() : 80;
    int muted  = host_api.get_muted  ? host_api.get_muted()  : 0;
    int vfoc = (cur_view == VIEW_OVERVIEW && ov_focus == 10);
    sh_fill_rect(608, 766, 572, 92, COL_BG);
    sh_rrect(608, 766, 572, 92, 12, vfoc ? COL_CARD_HI : COL_CARD, 1, vfoc ? COL_EMERALD : COL_BORDER, vfoc ? 2 : 1);
    sh_text(F_BOLD_15, 624, 795, vfoc ? "扬声器音量（←/→调 · ✓静音）" : "扬声器音量", COL_TEXT);
    char vval[24];
    if (muted) snprintf(vval, sizeof(vval), "已静音");
    else snprintf(vval, sizeof(vval), "%d%%", vol);
    sh_text(F_BOLD_13, 910 - sh_text_w(F_BOLD_13, vval), 795, vval, muted ? COL_ROSE : COL_EMERALD);
    sh_progress(624, 818, 286, 12, muted ? 0 : vol, COL_TRACK, COL_EMERALD);

    sh_rrect(R_HW_VOL_M.x, R_HW_VOL_M.y, R_HW_VOL_M.w, R_HW_VOL_M.h, 8, COL_INSET, 1, COL_BORDER, 1);
    sh_text_center(F_BOLD_18, R_HW_VOL_M.x, R_HW_VOL_M.w, R_HW_VOL_M.y + 23, "-", COL_TEXT);
    sh_rrect(R_HW_VOL_P.x, R_HW_VOL_P.y, R_HW_VOL_P.w, R_HW_VOL_P.h, 8, COL_INSET, 1, COL_BORDER, 1);
    sh_text_center(F_BOLD_18, R_HW_VOL_P.x, R_HW_VOL_P.w, R_HW_VOL_P.y + 23, "+", COL_TEXT);
    sh_rrect(R_HW_MUTE.x, R_HW_MUTE.y, R_HW_MUTE.w, R_HW_MUTE.h, 8,
             muted ? COL_ROSE_DIM : COL_INSET, 1, muted ? COL_ROSE : COL_BORDER, 1);
    sh_text_center(F_BOLD_13, R_HW_MUTE.x, R_HW_MUTE.w, R_HW_MUTE.y + 22,
                   muted ? "取消静音" : "静音", muted ? COL_ROSE : COL_TEXT_SEC);
}

static void draw_hardware_dock(void) {
    draw_hw_bright_card();
    draw_hw_vol_card();
}

/* Instant memcpy from pre-upscaled 840x630 cache (~2ms instead of ~120ms!) */
static void blit_mac_thumb_840x630(int ox, int oy) {
    if (!mac_stage_valid && mac_thumb_valid) build_mac_stage_cache();
    for (int dy = 0; dy < 630; dy++) {
        memcpy(sh_fb + (oy + dy) * SH_W + ox, mac_stage_fb + dy * 840, 840 * sizeof(uint16_t));
    }
}

static void draw_center_overview(void) {
    int mfoc = (cur_view == VIEW_OVERVIEW && ov_focus == 0);
    sh_rrect(R_MAC_STAGE.x, R_MAC_STAGE.y, R_MAC_STAGE.w, R_MAC_STAGE.h, 14, COL_CARD, 1,
             mfoc ? COL_BORDER_HI : COL_BORDER, mfoc ? 2 : 1);

    int mx = R_MAC_STAGE.x + 10; /* 30 */
    int my = R_MAC_STAGE.y + 10; /* 78 */
    sh_fill_rect(mx - 1, my - 1, 842, 632, rgb565(51, 65, 85));
    if (mac_thumb_valid) {
        blit_mac_thumb_840x630(mx, my);
    } else {
        sh_fill_rect(mx, my, 840, 630, rgb565(220, 220, 220));
    }

    int cap_y = my + 630; /* 708 */
    sh_circle(mx + 12, cap_y + 22, 4, COL_EMERALD);
    sh_text(F_BOLD_15, mx + 24, cap_y + 27, "Macintosh Plus · 1984", COL_TEXT);
    sh_text(F_REG_13,  mx + 220, cap_y + 27, "已挂起防误触 · 侧边十字键+✓×○□全控", COL_TEXT_MUTED);

    sh_rrect(mx + 634, cap_y + 8, 206, 28, 8, COL_SKY_DIM, 1, COL_SKY, 1);
    sh_text_center(F_BOLD_13, mx + 634, 206, cap_y + 27, "× / 电源键短按 返回 1984", COL_SKY);
}

static void draw_one_game_row(int vis_i) {
    int idx = rom_scroll + vis_i;
    if (vis_i < 0 || vis_i >= 7 || idx < 0 || idx >= num_roms) return;
    int row_h = 49, list_y = 198;
    int ry = list_y + vis_i * (row_h + 6);
    RomEntry *e = &rom_list[idx];
    int sel = (idx == rom_sel);
    sh_fill_rect(36, ry, 828, row_h, COL_CARD);
    sh_rrect(36, ry, 828, row_h, 10, sel ? COL_CARD_HI : COL_INSET, 1,
             sel ? COL_INDIGO : COL_BORDER, sel ? 2 : 1);

    /* Platform Badge */
    uint16_t bbg = COL_EMERALD_DIM, bfg = COL_EMERALD;
    if (strcmp(e->ext, "P8") == 0) { bbg = COL_ROSE_DIM; bfg = COL_ROSE; }
    else if (strcmp(e->ext, "GBC") == 0) { bbg = COL_SKY_DIM; bfg = COL_SKY; }
    else if (strcmp(e->ext, "GBA") == 0) { bbg = COL_INDIGO_DIM; bfg = COL_INDIGO; }
    sh_rrect(50, ry + 11, 50, 26, 6, bbg, 1, bfg, 1);
    sh_text_center(F_BOLD_13, 50, 50, ry + 29, e->ext, bfg);

    sh_text_clip(F_BOLD_15, 114, ry + 23, 560, e->title, COL_TEXT);

    char sub[96], szs[24];
    if (e->size_kb >= 1024) snprintf(szs, sizeof(szs), "%.1f MB", (double)e->size_kb / 1024.0);
    else snprintf(szs, sizeof(szs), "%ld KB", e->size_kb);
    snprintf(sub, sizeof(sub), "%s%s%s", szs,
             e->has_sav ? "  ·  有电池存档" : "",
             e->has_state ? "  ·  有即时存档" : "");
    sh_text(F_REG_13, 114, ry + 41, sub, (e->has_sav || e->has_state) ? COL_EMERALD : COL_TEXT_MUTED);

    if (sel) {
        sh_rrect(760, ry + 11, 90, 26, 7, COL_EMERALD_DIM, 1, COL_EMERALD, 1);
        sh_text_center(F_BOLD_13, 760, 90, ry + 29, "▶ 开玩", COL_EMERALD);
    }
}

static void draw_center_games(void) {
    sh_rrect(20, 68, 860, 684, 14, COL_CARD, 1, COL_BORDER, 1);

    /* Header */
    icon_gamepad(52, 99, COL_INDIGO);
    char hdr[72];
    if (num_roms > 0) snprintf(hdr, sizeof(hdr), "掌机游戏（共 %d 款 · GB / GBA / PICO-8）", num_roms);
    else snprintf(hdr, sizeof(hdr), "掌机游戏（GB / GBA / PICO-8）");
    sh_text(F_BOLD_18, 78, 106, hdr, COL_TEXT);

    sh_rrect(R_GAME_REFRESH.x, R_GAME_REFRESH.y, R_GAME_REFRESH.w, R_GAME_REFRESH.h, 8, COL_INDIGO_DIM, 1, COL_INDIGO, 1);
    sh_text_center(F_BOLD_13, R_GAME_REFRESH.x, R_GAME_REFRESH.w, R_GAME_REFRESH.y + 22, "刷新列表", COL_INDIGO);

    sh_rrect(R_GAME_BACK.x, R_GAME_BACK.y, R_GAME_BACK.w, R_GAME_BACK.h, 8, COL_INSET, 1, COL_BORDER, 1);
    sh_text_center(F_BOLD_13, R_GAME_BACK.x, R_GAME_BACK.w, R_GAME_BACK.y + 22, "返回", COL_TEXT_SEC);

    sh_fill_rect(36, 128, 828, 1, COL_BORDER);

    /* Bezel Gamepad Quick-Map Strip (matches physical XO-1 bezel: Right=✓, Bottom=×, Top=○, Left=□) */
    sh_rrect(36, 138, 828, 50, 8, COL_INSET, 1, COL_BORDER, 1);
    sh_text(F_BOLD_13, 52, 159, "实体键：左十字键=方向  ·  右✓=确认/A(O) · 下×=返回/B(X) · 上○=传游戏/Start · 左□=刷新/Select", COL_SKY);
    sh_text(F_REG_13,  52, 179, "旋转键：一键切换电子纸/背光  ·  短按电源键随时退出回列表（长按 4 秒照常关机）", COL_TEXT_MUTED);

    /* Scrollable ROM list (7 rows x 50px, y=198..582) */
    int max_rows = 7;
    if (rom_sel < rom_scroll) rom_scroll = rom_sel;
    if (rom_sel >= rom_scroll + max_rows) rom_scroll = rom_sel - max_rows + 1;

    if (num_roms == 0) {
        sh_text_center(F_BOLD_18, 36, 828, 370, "还没有放入掌机游戏", COL_TEXT_SEC);
        sh_text_center(F_REG_15,  36, 828, 404, "点下方「手机传游戏 ROM」通过浏览器直接传 .gb / .gbc / .gba / .p8 / .p8.png", COL_TEXT_MUTED);
    } else {
        for (int i = 0; i < max_rows && (rom_scroll + i) < num_roms; i++) {
            draw_one_game_row(i);
        }
    }

    /* Action Toolbar */
    int has_rom = (num_roms > 0);
    sh_rrect(R_GAME_PLAY.x, R_GAME_PLAY.y, R_GAME_PLAY.w, R_GAME_PLAY.h, 8,
             has_rom ? COL_EMERALD_DIM : COL_INSET, 1, has_rom ? COL_EMERALD : COL_BORDER, 1);
    sh_text_center(F_BOLD_15, R_GAME_PLAY.x, R_GAME_PLAY.w, R_GAME_PLAY.y + 26,
                   "▶ 启动选中游戏", has_rom ? COL_EMERALD : COL_TEXT_MUTED);

    int sharing = (share_pid > 0);
    sh_rrect(R_GAME_UPLOAD.x, R_GAME_UPLOAD.y, R_GAME_UPLOAD.w, R_GAME_UPLOAD.h, 8,
             sharing ? COL_SKY_DIM : COL_INSET, 1, sharing ? COL_SKY : COL_BORDER, 1);
    sh_text_center(F_BOLD_15, R_GAME_UPLOAD.x, R_GAME_UPLOAD.w, R_GAME_UPLOAD.y + 26,
                   sharing ? "关闭手机传游戏" : "手机传游戏 ROM", sharing ? COL_SKY : COL_TEXT);

    sh_rrect(R_GAME_DEL.x, R_GAME_DEL.y, R_GAME_DEL.w, R_GAME_DEL.h, 8,
             has_rom ? COL_ROSE_DIM : COL_INSET, 1, has_rom ? COL_ROSE : COL_BORDER, 1);
    sh_text_center(F_BOLD_13, R_GAME_DEL.x, R_GAME_DEL.w, R_GAME_DEL.y + 25,
                   "删除此游戏", has_rom ? COL_ROSE : COL_TEXT_MUTED);

    /* Bottom info banner */
    sh_rrect(36, 646, 828, 92, 10, sharing ? COL_SKY_DIM : COL_INSET, 1, sharing ? COL_SKY : COL_BORDER, 1);
    if (sharing) {
        sh_text(F_BOLD_15, 54, 676, "手机传游戏服务已开启（同一 Wi-Fi 下浏览器打开）：", COL_SKY);
        char url[96];
        snprintf(url, sizeof(url), "http://%s:8080/roms", telem.wifi_ip[0] ? telem.wifi_ip : "未连接Wi-Fi");
        sh_text(F_MONO_15, 54, 704, url, COL_TEXT);
        sh_text(F_REG_13,  54, 728, "支持上传 .gb / .gbc / .gba / .p8 / .p8.png 或 .zip，传完点右上角「刷新列表」", COL_TEXT_SEC);
    } else if (rom_msg[0]) {
        sh_text_clip(F_BOLD_15, 54, 682, 790, rom_msg, COL_SKY);
        sh_text(F_REG_13, 54, 714, "游戏目录：/opt/mac/roms/  ·  游戏中按 1/F5 即时存档，2/F7 即时读档 · 平板模式十字键选、× 启动", COL_TEXT_MUTED);
    } else {
        sh_text(F_BOLD_13, 54, 674, "键盘同样可用：方向键/WASD · X/K=A · Z/J=B · Q/E=L/R · Enter=Start · Tab/第3圆圈=快进", COL_TEXT_SEC);
        sh_text(F_REG_13,  54, 700, "快捷功能：1/F5 即时存档 · 2/F7 读档 · 第2圆圈切电子纸 · 第4圆圈截屏", COL_TEXT_MUTED);
        sh_text(F_REG_13,  54, 724, "点击「手机传游戏 ROM」可直接用手机浏览器往 XO-1 传新游戏（支持 PICO-8 卡带）", COL_TEXT_MUTED);
    }
}

static void draw_center_shots(void) {
    sh_rrect(20, 68, 860, 684, 14, COL_CARD, 1, COL_BORDER, 1);

    /* Header */
    icon_gallery(52, 99, COL_SKY);
    char hdr[64];
    if (num_shots > 0) snprintf(hdr, sizeof(hdr), "截屏管理（第 %d / %d 张）", shot_sel + 1, num_shots);
    else snprintf(hdr, sizeof(hdr), "截屏管理");
    sh_text(F_BOLD_18, 78, 106, hdr, COL_TEXT);

    sh_rrect(R_SHOT_SNAP.x, R_SHOT_SNAP.y, R_SHOT_SNAP.w, R_SHOT_SNAP.h, 8, COL_SKY_DIM, 1, COL_SKY, 1);
    sh_text_center(F_BOLD_13, R_SHOT_SNAP.x, R_SHOT_SNAP.w, R_SHOT_SNAP.y + 22, "立即截屏", COL_SKY);

    sh_rrect(R_SHOT_BACK.x, R_SHOT_BACK.y, R_SHOT_BACK.w, R_SHOT_BACK.h, 8, COL_INSET, 1, COL_BORDER, 1);
    sh_text_center(F_BOLD_13, R_SHOT_BACK.x, R_SHOT_BACK.w, R_SHOT_BACK.y + 22, "返回", COL_TEXT_SEC);

    sh_fill_rect(36, 128, 828, 1, COL_BORDER);

    /* Preview Stage (560x420 centered at x=170, y=144) */
    int px = 170, py = 144;
    sh_rrect(px - 6, py - 6, SHOT_PREV_W + 12, SHOT_PREV_H + 12, 10, COL_INSET, 1, COL_BORDER, 1);

    if (num_shots == 0) {
        sh_text_center(F_BOLD_18, px, SHOT_PREV_W, py + 195, "还没有截屏", COL_TEXT_SEC);
        sh_text_center(F_REG_15,  px, SHOT_PREV_W, py + 230, "按第 4 个圆圈键，或点击右上角「立即截屏」", COL_TEXT_MUTED);
    } else {
        load_shot_preview(shot_sel);
        if (shot_prev_valid) {
            for (int y = 0; y < SHOT_PREV_H; y++) {
                memcpy(sh_fb + (py + y) * SH_W + px, shot_prev_fb + y * SHOT_PREV_W, SHOT_PREV_W * sizeof(uint16_t));
            }
        } else {
            sh_text_center(F_REG_15, px, SHOT_PREV_W, py + 210, "无法读取该 PNG 截屏", COL_ROSE);
        }

        ShotEntry *e = &shot_list[shot_sel];
        char meta[128];
        snprintf(meta, sizeof(meta), "%s  ·  %ld KB  ·  1200×900 无损 PNG", e->name, e->size_kb);
        sh_text_center(F_MONO_13, 36, 828, 588, meta, COL_TEXT_SEC);
    }

    int can_prev = (num_shots > 1 && shot_sel > 0);
    int can_next = (num_shots > 1 && shot_sel + 1 < num_shots);

    sh_rrect(R_SHOT_PREV.x, R_SHOT_PREV.y, R_SHOT_PREV.w, R_SHOT_PREV.h, 8, COL_INSET, 1, can_prev ? COL_BORDER_HI : COL_BORDER, 1);
    sh_text_center(F_BOLD_13, R_SHOT_PREV.x, R_SHOT_PREV.w, R_SHOT_PREV.y + 24, "◀ 上一张", can_prev ? COL_TEXT : COL_TEXT_MUTED);

    sh_rrect(R_SHOT_NEXT.x, R_SHOT_NEXT.y, R_SHOT_NEXT.w, R_SHOT_NEXT.h, 8, COL_INSET, 1, can_next ? COL_BORDER_HI : COL_BORDER, 1);
    sh_text_center(F_BOLD_13, R_SHOT_NEXT.x, R_SHOT_NEXT.w, R_SHOT_NEXT.y + 24, "下一张 ▶", can_next ? COL_TEXT : COL_TEXT_MUTED);

    int sharing = (share_pid > 0);
    sh_rrect(R_SHOT_SHARE.x, R_SHOT_SHARE.y, R_SHOT_SHARE.w, R_SHOT_SHARE.h, 8,
             sharing ? COL_EMERALD_DIM : COL_INSET, 1, sharing ? COL_EMERALD : COL_BORDER, 1);
    sh_text_center(F_BOLD_13, R_SHOT_SHARE.x, R_SHOT_SHARE.w, R_SHOT_SHARE.y + 24,
                   sharing ? "关闭手机传图" : "手机局域网传图", sharing ? COL_EMERALD : COL_SKY);

    sh_rrect(R_SHOT_DEL.x, R_SHOT_DEL.y, R_SHOT_DEL.w, R_SHOT_DEL.h, 8,
             num_shots > 0 ? COL_ROSE_DIM : COL_INSET, 1, num_shots > 0 ? COL_ROSE : COL_BORDER, 1);
    sh_text_center(F_BOLD_13, R_SHOT_DEL.x, R_SHOT_DEL.w, R_SHOT_DEL.y + 24, "删除此图", num_shots > 0 ? COL_ROSE : COL_TEXT_MUTED);

    sh_rrect(36, 648, 828, 90, 10, sharing ? COL_EMERALD_DIM : COL_INSET, 1, sharing ? COL_EMERALD : COL_BORDER, 1);
    if (sharing) {
        sh_text(F_BOLD_15, 54, 678, "手机传图服务已开启（同一 Wi-Fi 下浏览器打开）：", COL_EMERALD);
        char url[96];
        snprintf(url, sizeof(url), "http://%s:8080", telem.wifi_ip[0] ? telem.wifi_ip : "未连接Wi-Fi");
        sh_text(F_MONO_15, 54, 706, url, COL_TEXT);
        sh_text(F_REG_13,  54, 728, "可直接在手机浏览全部截屏并一键保存原图", COL_TEXT_SEC);
    } else if (shot_msg[0]) {
        sh_text_clip(F_BOLD_15, 54, 684, 790, shot_msg, COL_SKY);
        sh_text(F_REG_13, 54, 714, "截屏保存目录：/opt/mac/screenshots/  ·  方向键 ←/→ 切换，Delete 删除", COL_TEXT_MUTED);
    } else {
        sh_text(F_BOLD_13, 54, 678, "保存目录：/opt/mac/screenshots/", COL_TEXT_SEC);
        sh_text(F_REG_13,  54, 704, "点击「手机局域网传图」可在手机浏览器直接下载所有截屏原图", COL_TEXT_MUTED);
        sh_text(F_REG_13,  54, 726, "快捷键：←/→ 翻页 · S 立即截屏 · Delete 删除 · Esc 返回", COL_TEXT_MUTED);
    }
}

static void draw_one_wifi_row(int vis_i) {
    int max_rows = wifi_pw_open ? 6 : 9;
    int idx = wifi_scroll + vis_i;
    if (vis_i < 0 || vis_i >= max_rows || idx < 0 || idx >= num_wifi_nets) return;
    int row_h = 52, list_y = 192;
    int ry = list_y + vis_i * (row_h + 6);
    WifiNet *w = &wifi_nets[idx];
    int selected = (idx == wifi_sel);
    sh_fill_rect(36, ry, 828, row_h, COL_CARD);
    sh_rrect(36, ry, 828, row_h, 10, selected ? COL_CARD_HI : COL_INSET, 1,
             selected ? COL_SKY : (w->is_cur ? COL_EMERALD : COL_BORDER), selected ? 2 : 1);

    int bars = rssi_to_bars(w->rssi);
    icon_wifi(64, ry + 26, bars, w->is_cur ? COL_EMERALD : (bars >= 2 ? COL_SKY : COL_AMBER));
    sh_text_clip(F_BOLD_15, 92, ry + 24, 560, w->ssid, COL_TEXT);

    char sub[64];
    snprintf(sub, sizeof(sub), "%s%s%s", w->sec,
             w->is_saved ? "  ·  已保存" : "",
             w->is_cur ? "  ·  当前已连接" : "");
    sh_text(F_REG_13, 92, ry + 43, sub, w->is_cur ? COL_EMERALD : COL_TEXT_MUTED);

    char db[20];
    snprintf(db, sizeof(db), "%d dBm", w->rssi);
    sh_text(F_MONO_13, 848 - sh_text_w(F_MONO_13, db), ry + 31, db, COL_TEXT_SEC);
}

static void draw_wifi_pw_box(void) {
    sh_fill_rect(36, 572, 828, 168, COL_CARD);
    sh_rrect(36, 572, 828, 168, 12, COL_TOPBAR, 1, COL_SKY, 2);
    char hdr[112];
    snprintf(hdr, sizeof(hdr), "连接到 %s（%s）", wifi_pw_ssid, wifi_pw_sec);
    sh_text_clip(F_BOLD_15, 54, 602, 790, hdr, COL_TEXT);

    sh_rrect(54, 622, 698, 40, 8, COL_INSET, 1, COL_SKY, 1);
    char disp[96];
    if (wifi_pw_len == 0) {
        snprintf(disp, sizeof(disp), "%s",
                 (strcmp(wifi_pw_sec, "OPEN") == 0 || strcmp(wifi_pw_sec, "开放") == 0)
                 ? "开放热点，直接按回车即可连接"
                 : (wifi_pw_saved ? "留空直接回车使用已保存密码，或输入新密码" : "请输入 Wi-Fi 密码..."));
        sh_text_clip(F_REG_15, 68, 647, 670, disp, COL_TEXT_MUTED);
    } else {
        if (wifi_pw_show) {
            snprintf(disp, sizeof(disp), "%s_", wifi_pw_buf);
        } else {
            int k = wifi_pw_len < 48 ? wifi_pw_len : 48;
            memset(disp, '*', (size_t)k);
            disp[k] = '_';
            disp[k + 1] = '\0';
        }
        sh_text_clip(F_MONO_15, 68, 648, 670, disp, COL_TEXT);
    }

    sh_rrect(R_WIFI_SHOW.x, R_WIFI_SHOW.y, R_WIFI_SHOW.w, R_WIFI_SHOW.h, 8, COL_CARD, 1, COL_BORDER, 1);
    sh_text_center(F_BOLD_13, R_WIFI_SHOW.x, R_WIFI_SHOW.w, R_WIFI_SHOW.y + 23, wifi_pw_show ? "隐藏" : "显示", COL_TEXT_SEC);

    sh_text(F_REG_13, 54, 714, "按 Enter 连接  ·  Tab 显示密码  ·  Esc 取消", COL_TEXT_MUTED);

    sh_rrect(R_WIFI_CANCEL.x, R_WIFI_CANCEL.y, R_WIFI_CANCEL.w, R_WIFI_CANCEL.h, 8, COL_CARD, 1, COL_BORDER, 1);
    sh_text_center(F_BOLD_13, R_WIFI_CANCEL.x, R_WIFI_CANCEL.w, R_WIFI_CANCEL.y + 24, "取消", COL_TEXT_SEC);

    sh_rrect(R_WIFI_CONN.x, R_WIFI_CONN.y, R_WIFI_CONN.w, R_WIFI_CONN.h, 8, COL_SKY_DIM, 1, COL_SKY, 1);
    sh_text_center(F_BOLD_13, R_WIFI_CONN.x, R_WIFI_CONN.w, R_WIFI_CONN.y + 24, "连接", COL_SKY);
}

static void draw_center_wifi(void) {
    sh_rrect(20, 68, 860, 684, 14, COL_CARD, 1, COL_BORDER, 1);

    icon_wifi(52, 99, 3, COL_EMERALD);
    sh_text(F_BOLD_18, 78, 106, "Wi-Fi 网络", COL_TEXT);

    sh_rrect(R_WIFI_RESCAN.x, R_WIFI_RESCAN.y, R_WIFI_RESCAN.w, R_WIFI_RESCAN.h, 8,
             async_kind == 1 ? COL_SKY_DIM : COL_INSET, 1, async_kind == 1 ? COL_SKY : COL_BORDER, 1);
    sh_text_center(F_BOLD_13, R_WIFI_RESCAN.x, R_WIFI_RESCAN.w, R_WIFI_RESCAN.y + 22,
                   async_kind == 1 ? "扫描中..." : "重新扫描", async_kind == 1 ? COL_SKY : COL_TEXT);

    sh_rrect(R_WIFI_BACK.x, R_WIFI_BACK.y, R_WIFI_BACK.w, R_WIFI_BACK.h, 8, COL_INSET, 1, COL_BORDER, 1);
    sh_text_center(F_BOLD_13, R_WIFI_BACK.x, R_WIFI_BACK.w, R_WIFI_BACK.y + 22, "返回", COL_TEXT_SEC);

    sh_fill_rect(36, 128, 828, 1, COL_BORDER);

    uint16_t sbg = wifi_msg_err ? COL_ROSE_DIM : COL_INSET;
    uint16_t sbd = wifi_msg_err ? COL_ROSE : COL_BORDER;
    sh_rrect(36, 140, 828, 40, 8, sbg, 1, sbd, 1);
    if (wifi_msg[0]) {
        sh_text_clip(F_REG_15, 52, 165, 796, wifi_msg, wifi_msg_err ? COL_ROSE : COL_SKY);
    } else if (strcmp(telem.wifi_state, "COMPLETED") == 0) {
        char st[128];
        snprintf(st, sizeof(st), "已连接：%s（%s）", telem.wifi_ssid, telem.wifi_ip);
        sh_text_clip(F_REG_15, 52, 165, 796, st, COL_EMERALD);
    } else {
        sh_text(F_REG_15, 52, 165, "当前未连接 Wi-Fi，请在下方选择热点", COL_TEXT_SEC);
    }

    int max_rows = wifi_pw_open ? 6 : 9;
    if (wifi_sel < wifi_scroll) wifi_scroll = wifi_sel;
    if (wifi_sel >= wifi_scroll + max_rows) wifi_scroll = wifi_sel - max_rows + 1;

    if (num_wifi_nets == 0 && async_kind != 1) {
        sh_text_center(F_REG_15, 36, 828, 360, "暂未扫描到可用 Wi-Fi 热点", COL_TEXT_MUTED);
    } else {
        for (int i = 0; i < max_rows && (wifi_scroll + i) < num_wifi_nets; i++) {
            draw_one_wifi_row(i);
        }
    }

    if (wifi_pw_open) {
        draw_wifi_pw_box();
    }
}

static void draw_center_confirm(void) {
    draw_center_overview();
    sh_rrect(174, 222, 552, 320, 16, COL_TOPBAR, 1,
             (conf_action == CONF_POWEROFF || conf_action == CONF_REBOOT) ? COL_ROSE : COL_AMBER, 2);

    sh_text(F_BOLD_22, 206, 286, conf_title, COL_TEXT);
    sh_fill_rect(206, 304, 488, 1, COL_BORDER);
    sh_text_clip(F_REG_15, 206, 350, 488, conf_desc1, COL_TEXT_SEC);
    sh_text_clip(F_REG_15, 206, 382, 488, conf_desc2, COL_TEXT_MUTED);

    sh_rrect(R_CONF_CANCEL.x, R_CONF_CANCEL.y, R_CONF_CANCEL.w, R_CONF_CANCEL.h, 10,
             conf_focus == 0 ? COL_CARD_HI : COL_CARD, 1, conf_focus == 0 ? COL_BORDER_HI : COL_BORDER, conf_focus == 0 ? 2 : 1);
    sh_text_center(F_BOLD_15, R_CONF_CANCEL.x, R_CONF_CANCEL.w, R_CONF_CANCEL.y + 27, "取消 (×)", conf_focus == 0 ? COL_TEXT : COL_TEXT_SEC);

    uint16_t obg = (conf_action == CONF_POWEROFF || conf_action == CONF_REBOOT) ? COL_ROSE_DIM : COL_AMBER_DIM;
    uint16_t obd = (conf_action == CONF_POWEROFF || conf_action == CONF_REBOOT) ? COL_ROSE : COL_AMBER;
    sh_rrect(R_CONF_OK.x, R_CONF_OK.y, R_CONF_OK.w, R_CONF_OK.h, 10, obg, 1, obd, conf_focus == 1 ? 2 : 1);
    sh_text_center(F_BOLD_15, R_CONF_OK.x, R_CONF_OK.w, R_CONF_OK.y + 27, "确认执行 (✓)", obd);
}

static void draw_bottom_hint(void) {
    sh_fill_rect(0, 866, SH_W, 1, COL_BORDER);
    sh_fill_rect(0, 867, SH_W, 33, COL_TOPBAR);
    const char *hint = "十字键移动  ·  ✓确认  ·  ×返回Mac  ·  旋转键切背光  ·  6立即播ASCII屏保(5分自动)";
    if (cur_view == VIEW_GAMES)
        hint = "十字键上下选游戏  ·  ✓启动游戏  ·  ×返回总览  ·  ○手机传ROM  ·  □刷新列表";
    else if (cur_view == VIEW_WIFI)
        hint = "十字键选热点  ·  ✓连接热点  ·  ×返回总览  ·  ○重新扫描";
    else if (cur_view == VIEW_SHOTS)
        hint = "十字键左右翻页  ·  ✓立即截屏  ·  ×返回总览  ·  ○手机传图  ·  □删除此图";
    else if (cur_view == VIEW_CONFIRM)
        hint = "十字键左右切换  ·  ✓确认执行  ·  ×取消返回";
    sh_text_center(F_REG_13, 0, SH_W, 888, hint, COL_TEXT_SEC);
}

static void shell_blit(int x, int y, int w, int h) {
    if (!is_open || !sh_dpy || !sh_win || !sh_surf.img) return;
    xo_shm_put(&sh_surf, sh_dpy, sh_win, sh_gc, x, y, w, h);
    XFlush(sh_dpy);
}

static void shell_draw(void) {
    if (!is_open || !sh_dpy || !sh_win || !sh_fb) return;
    cur_fb = sh_fb;
    cur_fb_w = SH_W;
    cur_fb_h = SH_H;

    sh_fill_rect(0, 0, SH_W, SH_H, COL_BG);

    draw_topbar();
    draw_right_rail();
    draw_hardware_dock();

    if (cur_view == VIEW_GAMES) draw_center_games();
    else if (cur_view == VIEW_SHOTS) draw_center_shots();
    else if (cur_view == VIEW_WIFI) draw_center_wifi();
    else if (cur_view == VIEW_CONFIRM) draw_center_confirm();
    else draw_center_overview();

    draw_bottom_hint();

    shell_blit(0, 0, SH_W, SH_H);
}

/* --- Fast Partial Redraw Helpers (MIT-SHM dirty rects: ~1-3ms instead of ~73ms+) --- */
static void shell_draw_topbar_and_telem(void) {
    if (!is_open || !sh_fb) return;
    cur_fb = sh_fb; cur_fb_w = SH_W; cur_fb_h = SH_H;
    draw_topbar();
    draw_telem_card();
    xo_shm_put(&sh_surf, sh_dpy, sh_win, sh_gc, 0, 0, SH_W, 56);
    xo_shm_put(&sh_surf, sh_dpy, sh_win, sh_gc, 896, 68, 284, 134);
    XFlush(sh_dpy);
}

void shell_redraw(void) {
    if (is_open) shell_draw();
}

void shell_redraw_hw(void) {
    if (!is_open || !sh_fb) return;
    cur_fb = sh_fb; cur_fb_w = SH_W; cur_fb_h = SH_H;
    draw_hardware_dock();
    shell_blit(20, 766, 1160, 92);
}

static void draw_mac_stage_border_only(void) {
    /* Only update the outer frame border around the 840x630 Mac preview (never re-blit center!) */
    int mfoc = (cur_view == VIEW_OVERVIEW && ov_focus == 0);
    uint16_t bd = mfoc ? COL_BORDER_HI : COL_BORDER;
    int bw = mfoc ? 2 : 1;
    int x = R_MAC_STAGE.x, y = R_MAC_STAGE.y, w = R_MAC_STAGE.w, h = R_MAC_STAGE.h;
    /* Redraw thin outer edge without touching x+9..x+850, y+9..y+640 */
    sh_fill_rect(x + 14, y, w - 28, bw, bd);
    sh_fill_rect(x + 14, y + bw, w - 28, 2 - bw, COL_CARD);
    sh_fill_rect(x + 14, y + h - bw, w - 28, bw, bd);
    sh_fill_rect(x + 14, y + h - 2, w - 28, 2 - bw, COL_CARD);
    sh_fill_rect(x, y + 14, bw, h - 28, bd);
    sh_fill_rect(x + bw, y + 14, 2 - bw, h - 28, COL_CARD);
    sh_fill_rect(x + w - bw, y + 14, bw, h - 28, bd);
    sh_fill_rect(x + w - 2, y + 14, 2 - bw, h - 28, COL_CARD);
    /* Redraw 4 small 16x16 corner regions via sh_rrect? Simpler: blit 4 narrow border strips */
    xo_shm_put(&sh_surf, sh_dpy, sh_win, sh_gc, x, y, w, 4);
    xo_shm_put(&sh_surf, sh_dpy, sh_win, sh_gc, x, y + h - 4, w, 4);
    xo_shm_put(&sh_surf, sh_dpy, sh_win, sh_gc, x, y, 4, h);
    xo_shm_put(&sh_surf, sh_dpy, sh_win, sh_gc, x + w - 4, y, 4, h);
}

static void shell_draw_ov_item(int f) {
    if (f == 0) {
        draw_mac_stage_border_only();
    } else if (f >= 1 && f <= 8) {
        Rect r = draw_rail_card_by_id(f);
        xo_shm_put(&sh_surf, sh_dpy, sh_win, sh_gc, r.x, r.y, r.w, r.h);
    } else if (f == 9) {
        draw_hw_bright_card();
        xo_shm_put(&sh_surf, sh_dpy, sh_win, sh_gc, 20, 766, 572, 92);
    } else if (f == 10) {
        draw_hw_vol_card();
        xo_shm_put(&sh_surf, sh_dpy, sh_win, sh_gc, 608, 766, 572, 92);
    }
}

static void shell_draw_ov_focus_move(int old_f, int new_f) {
    if (!is_open || !sh_fb || old_f == new_f) return;
    cur_fb = sh_fb; cur_fb_w = SH_W; cur_fb_h = SH_H;
    shell_draw_ov_item(old_f);
    shell_draw_ov_item(new_f);
    XFlush(sh_dpy);
}

static void shell_draw_games_move(int old_sel, int old_scroll) {
    if (!is_open || !sh_fb) return;
    cur_fb = sh_fb; cur_fb_w = SH_W; cur_fb_h = SH_H;
    int max_rows = 7;
    if (rom_sel < rom_scroll) rom_scroll = rom_sel;
    if (rom_sel >= rom_scroll + max_rows) rom_scroll = rom_sel - max_rows + 1;
    if (rom_scroll != old_scroll) {
        sh_fill_rect(36, 198, 828, max_rows * 55, COL_CARD);
        for (int i = 0; i < max_rows && (rom_scroll + i) < num_roms; i++) draw_one_game_row(i);
        shell_blit(36, 198, 828, max_rows * 55);
    } else {
        int r1 = old_sel - rom_scroll, r2 = rom_sel - rom_scroll;
        if (r1 >= 0 && r1 < max_rows) {
            draw_one_game_row(r1);
            xo_shm_put(&sh_surf, sh_dpy, sh_win, sh_gc, 36, 198 + r1 * 55, 828, 49);
        }
        if (r2 >= 0 && r2 < max_rows && r2 != r1) {
            draw_one_game_row(r2);
            xo_shm_put(&sh_surf, sh_dpy, sh_win, sh_gc, 36, 198 + r2 * 55, 828, 49);
        }
        XFlush(sh_dpy);
    }
}

static void shell_draw_wifi_move(int old_sel, int old_scroll) {
    if (!is_open || !sh_fb) return;
    cur_fb = sh_fb; cur_fb_w = SH_W; cur_fb_h = SH_H;
    int max_rows = wifi_pw_open ? 6 : 9;
    if (wifi_sel < wifi_scroll) wifi_scroll = wifi_sel;
    if (wifi_sel >= wifi_scroll + max_rows) wifi_scroll = wifi_sel - max_rows + 1;
    if (wifi_scroll != old_scroll) {
        sh_fill_rect(36, 192, 828, max_rows * 58, COL_CARD);
        for (int i = 0; i < max_rows && (wifi_scroll + i) < num_wifi_nets; i++) draw_one_wifi_row(i);
        shell_blit(36, 192, 828, max_rows * 58);
    } else {
        int r1 = old_sel - wifi_scroll, r2 = wifi_sel - wifi_scroll;
        if (r1 >= 0 && r1 < max_rows) {
            draw_one_wifi_row(r1);
            xo_shm_put(&sh_surf, sh_dpy, sh_win, sh_gc, 36, 192 + r1 * 58, 828, 52);
        }
        if (r2 >= 0 && r2 < max_rows && r2 != r1) {
            draw_one_wifi_row(r2);
            xo_shm_put(&sh_surf, sh_dpy, sh_win, sh_gc, 36, 192 + r2 * 58, 828, 52);
        }
        XFlush(sh_dpy);
    }
}

static void shell_draw_wifi_pw_only(void) {
    if (!is_open || !sh_fb || !wifi_pw_open) return;
    cur_fb = sh_fb; cur_fb_w = SH_W; cur_fb_h = SH_H;
    draw_wifi_pw_box();
    shell_blit(36, 572, 828, 168);
}

static void shell_draw_confirm_btns_only(void) {
    if (!is_open || !sh_fb || cur_view != VIEW_CONFIRM) return;
    cur_fb = sh_fb; cur_fb_w = SH_W; cur_fb_h = SH_H;
    sh_fill_rect(R_CONF_CANCEL.x, R_CONF_CANCEL.y, R_CONF_CANCEL.w, R_CONF_CANCEL.h, COL_TOPBAR);
    sh_rrect(R_CONF_CANCEL.x, R_CONF_CANCEL.y, R_CONF_CANCEL.w, R_CONF_CANCEL.h, 10,
             conf_focus == 0 ? COL_CARD_HI : COL_CARD, 1, conf_focus == 0 ? COL_BORDER_HI : COL_BORDER, conf_focus == 0 ? 2 : 1);
    sh_text_center(F_BOLD_15, R_CONF_CANCEL.x, R_CONF_CANCEL.w, R_CONF_CANCEL.y + 27, "取消 (×)", conf_focus == 0 ? COL_TEXT : COL_TEXT_SEC);

    uint16_t obg = (conf_action == CONF_POWEROFF || conf_action == CONF_REBOOT) ? COL_ROSE_DIM : COL_AMBER_DIM;
    uint16_t obd = (conf_action == CONF_POWEROFF || conf_action == CONF_REBOOT) ? COL_ROSE : COL_AMBER;
    sh_fill_rect(R_CONF_OK.x, R_CONF_OK.y, R_CONF_OK.w, R_CONF_OK.h, COL_TOPBAR);
    sh_rrect(R_CONF_OK.x, R_CONF_OK.y, R_CONF_OK.w, R_CONF_OK.h, 10, obg, 1, obd, conf_focus == 1 ? 2 : 1);
    sh_text_center(F_BOLD_15, R_CONF_OK.x, R_CONF_OK.w, R_CONF_OK.y + 27, "确认执行 (✓)", obd);
    shell_blit(R_CONF_CANCEL.x, R_CONF_CANCEL.y, (R_CONF_OK.x + R_CONF_OK.w) - R_CONF_CANCEL.x, R_CONF_CANCEL.h);
}

/* --- Actions --- */
static void open_confirm(int action, const char *title, const char *d1, const char *d2) {
    conf_action = action;
    conf_focus = 1;
    snprintf(conf_title, sizeof(conf_title), "%s", title);
    snprintf(conf_desc1, sizeof(conf_desc1), "%s", d1);
    snprintf(conf_desc2, sizeof(conf_desc2), "%s", d2);
    cur_view = VIEW_CONFIRM;
    shell_draw();
}

static void execute_confirm(void) {
    int act = conf_action;
    conf_action = CONF_NONE;
    cur_view = VIEW_OVERVIEW;
    if (act == CONF_EXIT_CONSOLE) {
        shell_close();
        if (host_api.exit_to_console) host_api.exit_to_console();
    } else if (act == CONF_RESTORE_DISK) {
        shell_close();
        if (host_api.restore_games_disk) host_api.restore_games_disk();
    } else if (act == CONF_REBOOT) {
        shell_close();
        if (host_api.safe_reboot) host_api.safe_reboot();
    } else if (act == CONF_POWEROFF) {
        shell_close();
        if (host_api.safe_poweroff) host_api.safe_poweroff();
    }
}

static void open_games_view(void) {
    cur_view = VIEW_GAMES;
    rom_msg[0] = '\0';
    refresh_roms_list();
    shell_draw();
}

static void launch_selected_rom(void) {
    if (num_roms <= 0 || rom_sel < 0 || rom_sel >= num_roms) return;
    if (!host_api.launch_emu) return;
    char path[256];
    snprintf(path, sizeof(path), "%s", rom_list[rom_sel].path);
    shell_close_keep_paused();
    host_api.launch_emu(path);
}

static void delete_current_rom(void) {
    if (num_roms <= 0 || rom_sel < 0 || rom_sel >= num_roms) return;
    char deleted[128];
    snprintf(deleted, sizeof(deleted), "%s", rom_list[rom_sel].title);
    unlink(rom_list[rom_sel].path);
    refresh_roms_list();
    snprintf(rom_msg, sizeof(rom_msg), "已删除游戏 %s", deleted);
    shell_draw();
}

static void open_shots_view(void) {
    cur_view = VIEW_SHOTS;
    shot_msg[0] = '\0';
    shot_prev_loaded[0] = '\0';
    refresh_shots_list();
    if (num_shots > 0) load_shot_preview(shot_sel);
    shell_draw();
}

static void delete_current_shot(void) {
    if (num_shots <= 0 || shot_sel < 0 || shot_sel >= num_shots) return;
    char deleted[64];
    snprintf(deleted, sizeof(deleted), "%s", shot_list[shot_sel].name);
    unlink(shot_list[shot_sel].path);
    shot_prev_loaded[0] = '\0';
    refresh_shots_list();
    if (num_shots > 0) load_shot_preview(shot_sel);
    else shot_prev_valid = 0;
    snprintf(shot_msg, sizeof(shot_msg), "已删除截屏 %s", deleted);
    shell_draw();
}

static void open_wifi_view(void) {
    cur_view = VIEW_WIFI;
    wifi_pw_open = 0;
    wifi_msg[0] = '\0';
    wifi_msg_err = 0;
    start_wifi_scan();
    shell_draw();
}

static void select_wifi_net(int idx) {
    if (idx < 0 || idx >= num_wifi_nets) return;
    wifi_sel = idx;
    WifiNet *w = &wifi_nets[idx];
    snprintf(wifi_pw_ssid, sizeof(wifi_pw_ssid), "%s", w->ssid);
    snprintf(wifi_pw_sec, sizeof(wifi_pw_sec), "%s", w->sec);
    wifi_pw_saved = w->is_saved;
    wifi_pw_buf[0] = '\0';
    wifi_pw_len = 0;
    wifi_pw_show = 0;
    wifi_pw_open = 1;
    shell_draw();
}

static void trigger_action(int id) {
    switch (id) {
        case 1: /* 掌机游戏 */
            if (cur_view == VIEW_GAMES) { cur_view = VIEW_OVERVIEW; shell_draw(); }
            else open_games_view();
            break;
        case 2: /* 截屏管理 */
            if (cur_view == VIEW_SHOTS) { cur_view = VIEW_OVERVIEW; shell_draw(); }
            else open_shots_view();
            break;
        case 3: /* Wi-Fi 网络 */
            if (cur_view == VIEW_WIFI) { cur_view = VIEW_OVERVIEW; shell_draw(); }
            else open_wifi_view();
            break;
        case 4: /* 退出到终端 */
            open_confirm(CONF_EXIT_CONSOLE, "退出 Macintosh 进入 Linux 终端？",
                         "将安全关闭 1984 虚拟机并切换到原生 Linux tty1 命令行。",
                         "之后随时输入 mac 回车即可重新回到 Macintosh。");
            break;
        case 5: /* 恢复全部磁盘 */
            open_confirm(CONF_RESTORE_DISK, "一键恢复全部 5 张 Macintosh 磁盘？",
                         "将从干净备份重置：系统盘 / Write&Paint / 游戏盘 / 工具盘 / Classics。",
                         "恢复完成后会自动安全重启 1984 Macintosh（不影响掌机 ROM 与存档）。");
            break;
        case 6: /* ASCII 屏保 */
            if (host_api.launch_screensaver) {
                shell_close_keep_paused();
                host_api.launch_screensaver();
            }
            break;
        case 7: /* 重启 Mac */
            shell_close();
            if (host_api.restart_mac) host_api.restart_mac();
            break;
        case 8: /* 安全关机 */
            open_confirm(CONF_POWEROFF, "安全关闭 XO-1 电源？",
                         "会先安全停掉 Mac 虚拟机并同步所有磁盘数据，再断电关机。",
                         "按「确认执行」或回车键立即关机。");
            break;
        case 9: /* 1984 网易云 */
            if (host_api.open_music) {
                shell_close_keep_paused();
                host_api.open_music();
            }
            break;
        case 10: /* Bili 1984 */
            if (host_api.open_bili) {
                shell_close_keep_paused();
                host_api.open_bili();
            }
            break;
    }
}

/* --- Evdev Key -> Printable ASCII (for Wi-Fi passwords) --- */
static char key_to_ascii(int code, int shift) {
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

/* --- Public API --- */
void shell_init(Display *dpy, int scr_num, Window root_win, const ShellHostAPI *api) {
    sh_dpy = dpy;
    sh_scr = scr_num;
    sh_root = root_win;
    if (api) host_api = *api;
    init_fonts();
}

int shell_is_open(void) {
    return is_open;
}

int shell_is_busy(void) {
    return (share_pid > 0 || async_kind != 0);
}

static void shell_open_internal(int recapture_thumb) {
    if (is_open || !sh_dpy) return;
    if (recapture_thumb || !mac_thumb_valid) capture_mac_thumb();

    if (!sh_win) {
        XSetWindowAttributes a;
        a.override_redirect = True;
        a.background_pixel = BlackPixel(sh_dpy, sh_scr);
        a.event_mask = ButtonPressMask | ExposureMask;
        sh_win = XCreateWindow(sh_dpy, sh_root, 0, 0, SH_W, SH_H, 0,
            CopyFromParent, InputOutput, CopyFromParent,
            CWOverrideRedirect | CWBackPixel | CWEventMask, &a);
        Cursor cur = XCreateFontCursor(sh_dpy, XC_left_ptr);
        XDefineCursor(sh_dpy, sh_win, cur);
        sh_gc = XCreateGC(sh_dpy, sh_win, 0, NULL);
        if (xo_shm_init(&sh_surf, sh_dpy, sh_scr, SH_W, SH_H)) {
            sh_fb = sh_surf.px;
        }
    }

    cur_view = VIEW_OVERVIEW;
    wifi_pw_open = 0;
    conf_action = CONF_NONE;
    host_status_msg[0] = '\0';
    is_open = 1;
    if (host_api.pause_mac) host_api.pause_mac(1);

    /* Fast open (<1ms telemetry): defer slow wpa_cli popen until after first frame is visible! */
    refresh_telem_fast();
    refresh_roms_list();
    refresh_shots_list();
    XMapRaised(sh_dpy, sh_win);
    XGrabKeyboard(sh_dpy, sh_win, True, GrabModeAsync, GrabModeAsync, CurrentTime);
    shell_draw();
    last_telem_ms = 0;
    telem_wifi_pending = 1;
}

void shell_open(void) {
    shell_open_internal(1);
}

void shell_open_keep_thumb(void) {
    shell_open_internal(0);
}

void shell_open_games(void) {
    if (!is_open) shell_open_internal(1);
    open_games_view();
}

void shell_open_games_keep_thumb(void) {
    if (!is_open) shell_open_internal(0);
    open_games_view();
}

void shell_open_shots(void) {
    if (!is_open) shell_open();
    open_shots_view();
}

void shell_close_keep_paused(void) {
    if (!is_open) return;
    async_cancel();
    stop_share_server();
    if (sh_win && sh_dpy) {
        XUngrabKeyboard(sh_dpy, CurrentTime);
        XUnmapWindow(sh_dpy, sh_win);
        XSync(sh_dpy, False);
    }
    is_open = 0;
    cur_view = VIEW_OVERVIEW;
    wifi_pw_open = 0;
    conf_action = CONF_NONE;
}

void shell_close(void) {
    if (!is_open) return;
    shell_close_keep_paused();
    if (host_api.pause_mac) host_api.pause_mac(0);
}

void shell_toggle(void) {
    if (is_open) shell_close();
    else shell_open();
}

void shell_tick(uint64_t now_ms) {
    if (!is_open) return;
    poll_async();
    if (host_status_until && now_ms >= host_status_until) {
        host_status_msg[0] = '\0';
        host_status_until = 0;
        shell_draw();
    }
    if (last_telem_ms == 0) last_telem_ms = now_ms;
    if (telem_wifi_pending && now_ms >= last_telem_ms && (now_ms - last_telem_ms >= 150)) {
        telem_wifi_pending = 0;
        refresh_telem_wifi();
        shell_draw_topbar_and_telem();
    } else if (now_ms >= last_telem_ms && (now_ms - last_telem_ms >= 4000)) {
        last_telem_ms = now_ms;
        refresh_telem();
        shell_draw_topbar_and_telem();
    }
}

int shell_handle_xevent(const XEvent *ev) {
    if (!is_open) return 0;
    if (ev->type == Expose && ev->xexpose.window == sh_win) {
        if (ev->xexpose.count == 0) {
            shell_blit(ev->xexpose.x, ev->xexpose.y, ev->xexpose.width, ev->xexpose.height);
        }
        return 1;
    }
    if (ev->type == ButtonPress && ev->xbutton.window == sh_win) {
        int x = ev->xbutton.x, y = ev->xbutton.y;

        if (pt_in(x, y, R_TOP_WIFI)) { open_wifi_view(); return 1; }

        for (int i = 0; i < 5; i++) {
            if (pt_in(x, y, R_LEFT_CARDS[i])) { trigger_action(i + 1); return 1; }
        }
        for (int i = 0; i < 3; i++) {
            if (pt_in(x, y, R_RIGHT_CARDS[i])) { trigger_action(i + 6); return 1; }
        }
        if (pt_in(x, y, R_MUSIC_CARD)) { trigger_action(9); return 1; }
        if (pt_in(x, y, R_BILI_CARD))  { trigger_action(10); return 1; }

        /* Always-visible bottom Hardware Dock clicks (fast partial redraw) */
        if (pt_in(x, y, R_HW_BRIGHT_M)) { if (host_api.step_bright) host_api.step_bright(-2); shell_redraw_hw(); return 1; }
        if (pt_in(x, y, R_HW_BRIGHT_P)) { if (host_api.step_bright) host_api.step_bright(+2); shell_redraw_hw(); return 1; }
        if (pt_in(x, y, R_HW_EPAPER))   { if (host_api.toggle_epaper) host_api.toggle_epaper(); shell_redraw_hw(); return 1; }
        if (pt_in(x, y, R_HW_VOL_M))    { if (host_api.step_volume) host_api.step_volume(-8); shell_redraw_hw(); return 1; }
        if (pt_in(x, y, R_HW_VOL_P))    { if (host_api.step_volume) host_api.step_volume(+8); shell_redraw_hw(); return 1; }
        if (pt_in(x, y, R_HW_MUTE))     { if (host_api.toggle_mute) host_api.toggle_mute(); shell_redraw_hw(); return 1; }

        if (cur_view == VIEW_CONFIRM) {
            if (pt_in(x, y, R_CONF_CANCEL)) { cur_view = VIEW_OVERVIEW; conf_action = CONF_NONE; shell_draw(); return 1; }
            if (pt_in(x, y, R_CONF_OK))     { execute_confirm(); return 1; }
            return 1;
        }

        if (cur_view == VIEW_GAMES) {
            if (pt_in(x, y, R_GAME_BACK))    { cur_view = VIEW_OVERVIEW; shell_draw(); return 1; }
            if (pt_in(x, y, R_GAME_REFRESH)) { refresh_roms_list(); snprintf(rom_msg, sizeof(rom_msg), "已刷新列表，共 %d 款游戏", num_roms); shell_draw(); return 1; }
            if (pt_in(x, y, R_GAME_PLAY))    { launch_selected_rom(); return 1; }
            if (pt_in(x, y, R_GAME_UPLOAD))  { toggle_share_server(); shell_draw(); return 1; }
            if (pt_in(x, y, R_GAME_DEL))     { delete_current_rom(); return 1; }
            for (int i = 0; i < 7 && (rom_scroll + i) < num_roms; i++) {
                Rect rr = { 36, 198 + i * 55, 828, 49 };
                if (pt_in(x, y, rr)) {
                    int clicked = rom_scroll + i;
                    if (clicked == rom_sel) {
                        launch_selected_rom();
                    } else {
                        int old_sel = rom_sel, old_sc = rom_scroll;
                        rom_sel = clicked;
                        shell_draw_games_move(old_sel, old_sc);
                    }
                    return 1;
                }
            }
            return 1;
        }

        if (cur_view == VIEW_SHOTS) {
            if (pt_in(x, y, R_SHOT_BACK))  { cur_view = VIEW_OVERVIEW; shell_draw(); return 1; }
            if (pt_in(x, y, R_SHOT_SNAP))  { save_mac_thumb_as_png(); shell_draw(); return 1; }
            if (pt_in(x, y, R_SHOT_PREV))  { if (shot_sel > 0) { shot_sel--; shell_draw(); } return 1; }
            if (pt_in(x, y, R_SHOT_NEXT))  { if (shot_sel + 1 < num_shots) { shot_sel++; shell_draw(); } return 1; }
            if (pt_in(x, y, R_SHOT_SHARE)) { toggle_share_server(); shell_draw(); return 1; }
            if (pt_in(x, y, R_SHOT_DEL))   { delete_current_shot(); return 1; }
            return 1;
        }

        if (cur_view == VIEW_WIFI) {
            if (pt_in(x, y, R_WIFI_BACK))   { cur_view = VIEW_OVERVIEW; wifi_pw_open = 0; shell_draw(); return 1; }
            if (pt_in(x, y, R_WIFI_RESCAN)) { start_wifi_scan(); shell_draw(); return 1; }
            if (wifi_pw_open) {
                if (pt_in(x, y, R_WIFI_SHOW))   { wifi_pw_show = !wifi_pw_show; shell_draw_wifi_pw_only(); return 1; }
                if (pt_in(x, y, R_WIFI_CANCEL)) { wifi_pw_open = 0; shell_draw(); return 1; }
                if (pt_in(x, y, R_WIFI_CONN))   { start_wifi_connect(wifi_pw_ssid, wifi_pw_buf); shell_draw(); return 1; }
            }
            int max_rows = wifi_pw_open ? 6 : 9;
            for (int i = 0; i < max_rows && (wifi_scroll + i) < num_wifi_nets; i++) {
                Rect rr = { 36, 192 + i * 58, 828, 52 };
                if (pt_in(x, y, rr)) { select_wifi_net(wifi_scroll + i); return 1; }
            }
            return 1;
        }

        /* Overview hero Mac click returns straight to 1984 Macintosh */
        if (pt_in(x, y, R_MAC_STAGE)) { shell_close(); return 1; }
        return 1;
    }
    return 0;
}

int shell_handle_key(int code, int val) {
    if (!is_open) return 0;

    if (code == KEY_LEFTSHIFT || code == KEY_RIGHTSHIFT) {
        wifi_shift = (val != 0);
        return 1;
    }

    if (val == 0) return 1;

    if (cur_view == VIEW_WIFI && wifi_pw_open) {
        if (code == KEY_ESC || code == BTN_SOUTH) {
            if (val == 1) { wifi_pw_open = 0; shell_draw(); }
            return 1;
        }
        if (code == KEY_ENTER || code == BTN_EAST) {
            if (val == 1) { start_wifi_connect(wifi_pw_ssid, wifi_pw_buf); shell_draw(); }
            return 1;
        }
        if (code == KEY_BACKSPACE) {
            if (wifi_pw_len > 0) { wifi_pw_buf[--wifi_pw_len] = '\0'; shell_draw_wifi_pw_only(); }
            return 1;
        }
        if ((code == KEY_TAB || code == BTN_NORTH) && val == 1) {
            wifi_pw_show = !wifi_pw_show;
            shell_draw_wifi_pw_only();
            return 1;
        }
        char ch = key_to_ascii(code, wifi_shift);
        if (ch && wifi_pw_len < 63) {
            wifi_pw_buf[wifi_pw_len++] = ch;
            wifi_pw_buf[wifi_pw_len] = '\0';
            shell_draw_wifi_pw_only();
        }
        return 1;
    }

    /* Allow key repeat for D-Pad & arrow navigation/sliders across all views */
    int is_nav = (code == KEY_UP || code == KEY_DOWN || code == KEY_LEFT || code == KEY_RIGHT ||
                  code == BTN_DPAD_UP || code == BTN_DPAD_DOWN || code == BTN_DPAD_LEFT || code == BTN_DPAD_RIGHT);
    if (val != 1 && !is_nav) return 1;

    /* Physical XO-1 Bezel Buttons: BTN_EAST=✓(Confirm), BTN_SOUTH=×(Back), BTN_NORTH=○(Primary), BTN_WEST=□(Secondary) */
    if (cur_view == VIEW_CONFIRM) {
        if (code == KEY_ESC || code == BTN_SOUTH) { cur_view = VIEW_OVERVIEW; conf_action = CONF_NONE; shell_draw(); }
        else if (code == KEY_LEFT || code == BTN_DPAD_LEFT) { if (conf_focus != 0) { conf_focus = 0; shell_draw_confirm_btns_only(); } }
        else if (code == KEY_RIGHT || code == BTN_DPAD_RIGHT) { if (conf_focus != 1) { conf_focus = 1; shell_draw_confirm_btns_only(); } }
        else if (code == KEY_ENTER || code == BTN_EAST) {
            if (conf_focus == 0) { cur_view = VIEW_OVERVIEW; conf_action = CONF_NONE; shell_draw(); }
            else execute_confirm();
        }
        return 1;
    }

    if (cur_view == VIEW_GAMES) {
        if (code == KEY_ESC || code == BTN_SOUTH) { cur_view = VIEW_OVERVIEW; shell_draw(); }
        else if (code == KEY_MENU) { shell_close(); }
        else if (code == KEY_UP || code == BTN_DPAD_UP) {
            if (rom_sel > 0) { int os = rom_sel, osc = rom_scroll; rom_sel--; shell_draw_games_move(os, osc); }
        }
        else if (code == KEY_DOWN || code == BTN_DPAD_DOWN) {
            if (rom_sel + 1 < num_roms) { int os = rom_sel, osc = rom_scroll; rom_sel++; shell_draw_games_move(os, osc); }
        }
        else if (code == KEY_ENTER || code == BTN_EAST) { launch_selected_rom(); }
        else if (code == BTN_NORTH) { toggle_share_server(); shell_draw(); }
        else if (code == KEY_R || code == BTN_WEST) { refresh_roms_list(); snprintf(rom_msg, sizeof(rom_msg), "已刷新列表，共 %d 款游戏", num_roms); shell_draw(); }
        else if (code == KEY_DELETE || code == KEY_BACKSPACE) { delete_current_rom(); }
        else if (code >= KEY_1 && code <= KEY_8) { trigger_action(code - KEY_1 + 1); }
        return 1;
    }

    if (cur_view == VIEW_SHOTS) {
        if (code == KEY_ESC || code == BTN_SOUTH) { cur_view = VIEW_OVERVIEW; shell_draw(); }
        else if (code == KEY_MENU) { shell_close(); }
        else if (code == KEY_LEFT || code == KEY_UP || code == BTN_DPAD_LEFT || code == BTN_DPAD_UP) { if (shot_sel > 0) { shot_sel--; shell_draw(); } }
        else if (code == KEY_RIGHT || code == KEY_DOWN || code == BTN_DPAD_RIGHT || code == BTN_DPAD_DOWN) { if (shot_sel + 1 < num_shots) { shot_sel++; shell_draw(); } }
        else if (code == KEY_S || code == BTN_EAST) { save_mac_thumb_as_png(); shell_draw(); }
        else if (code == BTN_NORTH) { toggle_share_server(); shell_draw(); }
        else if (code == KEY_DELETE || code == KEY_BACKSPACE || code == BTN_WEST) { delete_current_shot(); }
        else if (code >= KEY_1 && code <= KEY_8) { trigger_action(code - KEY_1 + 1); }
        return 1;
    }

    if (cur_view == VIEW_WIFI) {
        if (code == KEY_ESC || code == BTN_SOUTH) { cur_view = VIEW_OVERVIEW; shell_draw(); }
        else if (code == KEY_MENU) { shell_close(); }
        else if (code == KEY_UP || code == BTN_DPAD_UP) {
            if (wifi_sel > 0) { int os = wifi_sel, osc = wifi_scroll; wifi_sel--; shell_draw_wifi_move(os, osc); }
        }
        else if (code == KEY_DOWN || code == BTN_DPAD_DOWN) {
            if (wifi_sel + 1 < num_wifi_nets) { int os = wifi_sel, osc = wifi_scroll; wifi_sel++; shell_draw_wifi_move(os, osc); }
        }
        else if (code == KEY_ENTER || code == BTN_EAST) { select_wifi_net(wifi_sel); }
        else if (code == KEY_R || code == BTN_NORTH) { start_wifi_scan(); shell_draw(); }
        else if (code >= KEY_1 && code <= KEY_8) { trigger_action(code - KEY_1 + 1); }
        return 1;
    }

    /* Overview full console gamepad + keyboard control (instant partial dirty-rect redraw!) */
    if (code == KEY_ESC || code == KEY_MENU || code == BTN_SOUTH) { shell_close(); return 1; }
    if (code >= KEY_1 && code <= KEY_8) {
        ov_focus = code - KEY_1 + 1;
        trigger_action(ov_focus);
        return 1;
    }
    if (code == KEY_9 || code == KEY_M) {
        trigger_action(9);
        return 1;
    }
    if (code == KEY_0 || code == KEY_B) {
        trigger_action(10);
        return 1;
    }
    if (code == BTN_NORTH) {
        ov_focus = 1;
        open_games_view();
        return 1;
    }
    if (code == BTN_WEST) {
        int old_f = ov_focus;
        if (ov_focus == 0) ov_focus = 1;
        else if (ov_focus >= 1 && ov_focus <= 8) ov_focus = 9;
        else if (ov_focus == 9) ov_focus = 10;
        else ov_focus = 0;
        shell_draw_ov_focus_move(old_f, ov_focus);
        return 1;
    }
    if (code == KEY_UP || code == BTN_DPAD_UP) {
        int old_f = ov_focus;
        if (ov_focus >= 2 && ov_focus <= 7) ov_focus--;
        else if (ov_focus == 8) ov_focus = 6;
        else if (ov_focus == 9) ov_focus = 0;
        else if (ov_focus == 10) ov_focus = 7;
        else if (ov_focus == 1) ov_focus = 9;
        shell_draw_ov_focus_move(old_f, ov_focus);
        return 1;
    }
    if (code == KEY_DOWN || code == BTN_DPAD_DOWN) {
        int old_f = ov_focus;
        if (ov_focus == 0) ov_focus = 9;
        else if (ov_focus >= 1 && ov_focus <= 6) ov_focus++;
        else if (ov_focus == 7 || ov_focus == 8) ov_focus = 10;
        else if (ov_focus == 9) ov_focus = 10;
        else if (ov_focus == 10) ov_focus = 1;
        shell_draw_ov_focus_move(old_f, ov_focus);
        return 1;
    }
    if (code == KEY_LEFT || code == BTN_DPAD_LEFT) {
        if (ov_focus == 9) { if (host_api.step_bright) host_api.step_bright(-1); shell_redraw_hw(); }
        else if (ov_focus == 10) { if (host_api.step_volume) host_api.step_volume(-6); shell_redraw_hw(); }
        else {
            int old_f = ov_focus;
            if (ov_focus == 8) ov_focus = 7;
            else if (ov_focus >= 1 && ov_focus <= 7) ov_focus = 0;
            shell_draw_ov_focus_move(old_f, ov_focus);
        }
        return 1;
    }
    if (code == KEY_RIGHT || code == BTN_DPAD_RIGHT) {
        if (ov_focus == 9) { if (host_api.step_bright) host_api.step_bright(+1); shell_redraw_hw(); }
        else if (ov_focus == 10) { if (host_api.step_volume) host_api.step_volume(+6); shell_redraw_hw(); }
        else {
            int old_f = ov_focus;
            if (ov_focus == 0) ov_focus = 1;
            else if (ov_focus == 7) ov_focus = 8;
            shell_draw_ov_focus_move(old_f, ov_focus);
        }
        return 1;
    }
    if (code == KEY_ENTER || code == BTN_EAST) {
        if (ov_focus == 0) shell_close();
        else if (ov_focus >= 1 && ov_focus <= 8) trigger_action(ov_focus);
        else if (ov_focus == 9) { if (host_api.toggle_epaper) host_api.toggle_epaper(); shell_redraw_hw(); }
        else if (ov_focus == 10) { if (host_api.toggle_mute) host_api.toggle_mute(); shell_redraw_hw(); }
        return 1;
    }
    return 1;
}
